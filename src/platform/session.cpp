#include "platform/session.hpp"

#include "render/cloak.hpp"
#include "render/side_colour.hpp"
#include "platform/audio.hpp"
#include "platform/cheat_menu.hpp"
#include "platform/community_menu.hpp"
#include "platform/campaign_screens.hpp"
#include "platform/net_game.hpp"
#include "platform/mp_files.hpp"
#include "game/save_check.hpp"
#include "platform/game_options.hpp"
#include "platform/pointer.hpp"
#include "platform/preset_previews.hpp"
#include "platform/rally_ui.hpp"
#include "platform/ingame_pages.hpp"
#include "platform/settings.hpp"
#include "platform/sim_test.hpp"
#include "platform/sound_bank.hpp"
#include "platform/ui.hpp"
#include "render/art_pack.hpp"
#include "render/mem_stats.hpp"
#include "render/frame_probe.hpp"
#include "render/haze_noise.hpp"
#include "render/bloom.hpp"
#include "render/hdr.hpp"
#include "render/build_icons.hpp"
#include "render/classic_sidebar.hpp"
#include "render/effects.hpp"
#include "render/command_panel.hpp"
#include "render/ui_text.hpp"
#include "render/minimap.hpp"
#include "render/phone_hud.hpp"
#include "render/scene_lights.hpp"
#include "render/sidebar.hpp"
#include "render/ui_skin.hpp"
#include "render/sprites.hpp"
#include "render/text.hpp"
#include "render/tileset.hpp"
#include "render3d/gpu.hpp"
#include "render3d/models.hpp"
#include "render3d/renderer3d.hpp"
#include "render3d/terrain_bake.hpp"

#include <algorithm>
#include <filesystem>
#include <array>
#include "game/placement_exits.hpp"

#include <cmath>
#include <cstdlib>
#include "render/lighting.hpp"
#include <cstdio>
#include <ctime>
#include <sstream>

namespace d2k::platform {

// Settings::EffectsIntensity maps onto render::FxIntensity by value (Session sets it on the effects every frame).
static_assert(int(Settings::EffectsIntensity::Clean) == int(render::FxIntensity::Clean) &&
              int(Settings::EffectsIntensity::Balanced) == int(render::FxIntensity::Balanced) &&
              int(Settings::EffectsIntensity::Cinematic) == int(render::FxIntensity::Cinematic));

namespace {

// The allowed camera range on one axis (world px): the map's [0, world - view]; with `beyond` (Enhanced 2D, Sandstorm
// shroud: the storm goes on past the map's edges): a map that fits on screen may be moved anywhere inside it (its
// edges touch the screen's edges at most: [world - view, 0]); a bigger map scrolls a small margin (3 cells) past its edges.
void cameraRange(float world, float view, bool beyond, float& lo, float& hi) {
    if (!beyond) {
        lo = 0.0f;
        hi = std::max(0.0f, world - view);
    } else if (world <= view) {
        lo = world - view;
        hi = 0.0f;
    } else {
        lo = -3 * 32.0f;
        hi = world - view + 3 * 32.0f;
    }
}

void clampCamera(render::Camera& cam, const game::Scenario& s, int viewW, int viewH, bool beyond = false) {
    float lx, hx, ly, hy;
    cameraRange(s.width * 32.0f, viewW / cam.zoom, beyond, lx, hx);
    cameraRange(s.height * 32.0f, viewH / cam.zoom, beyond, ly, hy);
    cam.x = std::clamp(cam.x, lx, hx);
    cam.y = std::clamp(cam.y, ly, hy);
}

// Screenshots of the production UI (--sidebar-page demo-base; debug, uses the cheat orders):
// tech level 9, 20000 credits, every buildable structure once (walls / concrete / turrets / yards
// left out) plus extra power, spawned around the player's first building, then a few units queued.
void demoBase(game::World& w, int side) {
    w.orderCheatTechLevel(side, 9);
    w.orderCheatSetCredits(side, 20000);
    {  // the house's palace weapons / air strike on the sidebar (the specials slot)
        const auto& U = w.rules().templates->bin.units;
        const int bit = 1 << w.sides()[side].house;
        for (int t = 0; t < int(std::size(U)); ++t)
            if (render::specialBuildUnit(U[t].specialBehavior) && (U[t].ownerHouse & bit))
                w.orderCheatUnitOverride(side, t, game::BuildOverride::Allowed);
    }
    w.tick();
    const auto& me = w.sides()[side];
    if (me.firstBuilding < 0) return;
    const auto& T = w.rules().templates->bin;
    const int cx = me.buildings[me.firstBuilding].tileX, cy = me.buildings[me.firstBuilding].tileY;
    std::vector<int> done;
    int power = -1;
    auto spawn = [&](int type) {
        bool placed = false;
        for (int r = 3; r < 30 && !placed; ++r)
            for (int dy = -r; dy <= r && !placed; dy += 1)
                for (int dx = -r; dx <= r && !placed; dx += 1) {
                    if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                    const int tx = cx + dx, ty = cy + dy;
                    // One free tile around the footprint so the base stays walkable.
                    if (!w.canCheatSpawnBuilding(type, tx, ty) || !w.canCheatSpawnBuilding(type, tx - 1, ty - 1) ||
                        !w.canCheatSpawnBuilding(type, tx + 1, ty + 1))
                        continue;
                    placed = w.orderCheatSpawnBuilding(side, type, tx, ty, true);
                }
        w.tick();
    };
    // Rounds: each new structure may unlock more (prerequisites).
    for (int round = 0; round < 8; ++round) {
        bool any = false;
        for (const auto& o : w.buildableBuildings(side)) {
            const int beh = T.buildings[o.type].specialBehavior;
            if (beh == game::building_behaviour::kWall || beh == game::building_behaviour::kConcrete ||
                beh == game::building_behaviour::kTurret || beh == game::building_behaviour::kConstructionYard ||
                std::find(done.begin(), done.end(), o.type) != done.end())
                continue;
            if (power < 0) {  // the first in sidebar order: the windtrap, three more of it
                power = o.type;
                for (int i = 0; i < 3; ++i) spawn(o.type);
            }
            done.push_back(o.type);
            spawn(o.type);
            any = true;
        }
        if (!any) break;
    }
    for (int i = 0; i < 10 && power >= 0 && w.economy(side).powerPercent < 130; ++i) spawn(power);
    SDL_Log("demo-base: %d structures, power %u%%, %zu unit icons", int(done.size()), w.economy(side).powerPercent,
            w.buildableUnits(side).size());
    int queued = 0;
    for (const auto& o : w.buildableUnits(side)) {
        if (render::specialBuildUnit(T.units[o.type].specialBehavior)) continue;
        if (queued == 0) w.orderAutoAdd(side, o.type, 3);
        else if (queued == 2) w.orderAutoInfinite(side, o.type);
        else if (queued < 4) w.orderAutoAdd(side, o.type, 1);
        ++queued;
    }
    w.tick();
}

}  // namespace

Session::Session(SDL_Renderer* r, std::unique_ptr<GameData> data, Settings& settings, Audio* audio, SoundBank* sounds,
                 const SessionConfig& cfg)
    : r_(r), data_(std::move(data)), settings_(settings), audio_(audio), sounds_(sounds), cfg_(cfg) {
    asyncModels_ = cfg.asyncModels;
    tacticalPaused_ = cfg.tacticalPause;  // --tactical-pause (screenshots)
    const GameData& g = *data_;
    out_ = std::make_unique<ChannelOutput>(audio_ && audio_->ok() ? audio_ : nullptr, sounds_);
    if (sounds_) {
        snd_.setMoneyTick(sounds_->idOf("S_MONEYTICK"));
        // The Modern announcer's line classes (game/sound_system.hpp): "ready" lines are never dropped, repeated
        // warnings give way to them. Same lines as the original's, only their handling differs.
        for (const char* pre : {"S_", "H_", "O_"}) {
            for (const char* n : {"BUILDREADY", "UNITREADY", "DEATHREADY", "NEWOPTIONS"})
                snd_.setLineClass(sounds_->idOf(std::string(pre) + n), game::SoundSystem::LineClass::Essential);
            for (const char* n : {"UNDERATTACK", "HARVATTACK", "UNITLOST", "BUILDINGLOST", "WORMATTACK", "LOWPOWER", "LOWMONEY", "SILOSNEEDED"})
                snd_.setLineClass(sounds_->idOf(std::string(pre) + n), game::SoundSystem::LineClass::Warning);
        }
    }
    // The session plays as the mission's side (Missions/<map>.ini SideId); skirmish: side 0;
    // multiplayer: --mp-view (or the first player's side).
    playerSide_ = g.start.skirmish ? 0 : g.playerSide;
    if (g.start.mp) playerSide_ = cfg.mpView >= 0 && cfg.mpView < g.start.mp->humanSideCount() ? cfg.mpView : g.start.mp->sideOf(0);
    net_ = cfg.net;
    if (net_ && net_->session) playerSide_ = net_->session->localSide();  // each machine views its own side
    replay_ = cfg.replay;
    SDL_Log("Playing as side %d (house %d)", playerSide_,
            g.start.skirmish ? g.start.sk.playerHouse : int(g.mission.houseId[playerSide_]));

    // Free player colours: the ramps of the lobby's custom colours go into the colour table's spare rows first.
    if (replay_) render::fillCustomColours(data_->colours, replay_->start);
    else if (g.start.mp) render::fillCustomColours(data_->colours, *g.start.mp);

    appliedGraphics_ = settings_.graphics;
    const bool enhanced = settings_.enhanced();
    atlas_ = std::make_unique<render::TileAtlas>(r_, g.tiles, enhanced);
    sprites_ = std::make_unique<render::SpriteCache>(r_, g.sprites, g.colours);
    if (enhanced) sprites_->setHq(true);
    mapRenderer_ = std::make_unique<render::MapRenderer>(r_, *atlas_, *sprites_, g.templates);
    mapRenderer_->enableArtPrefetch();  // art-pack frames prepared on worker threads (render/sprites.hpp)
    {
        // Sprite texture memory: unlimited on the desktop; the iPad / phone keep an LRU budget and
        // prefetch less (one neighbour each side, only what is on screen). D2K_SPRITE_BUDGET_MB
        // (and D2K_SPRITE_RADIUS) override - measurements on the desktop.
        std::size_t mb = 0;
        int radius = render::SpriteCache::kNeighbours;
        if constexpr (kTouchPlatform) {
            mb = isPhoneDevice() ? 256 : 384;
            radius = 1;
            lightPrefetch_ = true;
        }
        if (const char* e = std::getenv("D2K_SPRITE_BUDGET_MB"); e && *e) {
            mb = std::size_t(std::max(0, std::atoi(e)));
            radius = 1;
            lightPrefetch_ = mb > 0;
        }
        if (const char* e = std::getenv("D2K_SPRITE_RADIUS"); e && *e) radius = std::atoi(e);
        sprites_->setMemoryBudget(mb << 20, radius);
    }
    vehicleMotion_ = std::make_unique<render::VehicleMotion>(g.templates);
    mapRenderer_->playerSide = playerSide_;
    if (cfg.reveal) mapRenderer_->showShroud = false;
    mapRenderer_->classicSelection = !enhanced;
    mapRenderer_->healthBars = static_cast<int>(settings_.healthBars);
    {  // the cursor puff: EX_PUFF = Templates.bin groupIds[57] (AddCursorPuffAnimationToQueue 0x456d50)
        const int gid = g.templates.bin.groupIds[57];
        if (gid >= 0 && gid < int(g.templates.animationArtFirstFrame.size()) && gid < int(g.templates.animationArtFrames.size()))
            orderFeedback_.setPuffArt(g.templates.animationArtFirstFrame[std::size_t(gid)],
                                      g.templates.animationArtFrames[std::size_t(gid)]);
    }
    appliedArtPack_ = enhanced ? "upscaled" : "";
    appliedTerrainKey_ = enhanced ? "hq|" : "classic";
    syncVisuals();
    minimap_ = std::make_unique<render::Minimap>(r_, g.tiles, g.colours);
    text_ = std::make_unique<render::TextRenderer>(r_, g.font);
    skin_ = std::make_unique<render::UiSkin>(r_, *text_, g.colours);
    command_ = std::make_unique<render::CommandPanel>(*skin_);
    iconSprites_ = std::make_unique<render::SpriteCache>(r_, g.sprites, g.colours);
    iconSprites_->setHq(true);
    sidebar_ = std::make_unique<render::Sidebar>(*skin_, *iconSprites_);
    sidebar_->setStrings(&g.text);
    hud_ = std::make_unique<render::PhoneHud>(*skin_, *iconSprites_);
    {  // the phone layout's quick-build pins and order counts (Settings::quickBuildPins / Counts)
        std::stringstream pins(settings_.quickBuildPins), counts(settings_.quickBuildCounts);
        for (std::string t; std::getline(pins, t, ',');)
            if (!t.empty()) quickPins_.push_back(std::atoi(t.c_str()));
        for (std::string t; std::getline(counts, t, ',');)
            if (const auto c = t.find(':'); c != std::string::npos) quickCounts_[std::atoi(t.c_str())] = std::atoi(t.c_str() + c + 1);
    }
    hudActiveNs_ = SDL_GetTicksNS();
    syncUiArt();
    uiSprites_ = std::make_unique<render::SpriteCache>(r_, g.ui, g.colours);
    if (g.ui.frames.size() >= 55) {
        render::ClassicSidebar::Assets a{g.ui, g.uibb, g.haveFontCol ? &g.fontCol : nullptr, g.fontColPalette,
                                         g.sprites, g.colours, g.templates};
        if (const std::string* t = g.text.find("Ready")) a.readyText = *t;
        if (const std::string* t = g.text.find("Hold")) a.holdText = *t;
        a.text = &g.text;
        a.tileAtr = &g.tileAtr;
        classic_ = std::make_unique<render::ClassicSidebar>(r_, std::move(a));
    } else {
        SDL_Log("UI_ENG.R16 missing or incomplete: the Original graphics mode uses the modern panel");
    }

    // The zoom of the last played game (Settings::lastZoom; owner 2026-11-14), unless --zoom asked for another:
    // here at the start of every game (syncGraphics only runs when the graphics mode changes). The display's
    // pixel density is applied by layout() (ppp_ starts at 1). Previews / one-frame runs: lastZoom is 0.
    cam_.zoom = !cfg_.presetPreview && cfg_.zoom == 1.0f && settings_.lastZoom > 0.1f && !classicUi()
                    ? std::clamp(settings_.lastZoom, render::kMinZoom, render::kMaxZoom3D) : cfg_.zoom;
    const bool savedZoom = cam_.zoom != cfg_.zoom;
    camTilt_ = cfg_.cameraTilt ? render3d::radians(std::clamp(*cfg_.cameraTilt, 0.0f, 66.0f)) : render3d::Camera3D::kDefaultTilt;
    camYaw_ = cfg_.cameraYaw ? render3d::radians(*cfg_.cameraYaw) : 0.0f;
    sync3d();
    if (savedZoom) {  // the saved zoom within this view's range (3D goes closer than 2D)
        cam_.zoom = render::clampZoom(cam_.zoom, r3d_ != nullptr);
        SDL_Log("Zoom: %.2f (from the last game)", cam_.zoom);
    }
    if (classicPeekAvailable()) ensureClassicPeek();  // the classic view key: instant from the first press
    last_ = SDL_GetTicksNS();
    createWorld();
    if (modelsAfterWorld_) {  // (syncModels in sync3d above waited for the world)
        modelsAfterWorld_ = false;
        syncModels();
        last_ = SDL_GetTicksNS();  // the game starts after the models are read
    }
    cursorMode_ = cfg_.cursorMode;
    // Phone layout screenshots: "drawer", "hide-ui", "radar-large", "radar-off", "idle", "awake", "place"
    // (the first buildable building follows --cursor-at), comma-separated.
    auto page = [&](const char* name) { return ("," + cfg_.sidebarPage + ",").find("," + std::string(name) + ",") != std::string::npos; };
    phoneDrawer_ = page("drawer") || page("starport") || page("upgrade");
    phoneHidden_ = page("hide-ui");
    phoneRadar_ = page("radar-large") ? 1 : page("radar-off") ? 2 : 0;
    hudIdleForced_ = page("idle");
    hudAwakeForced_ = page("awake");  // never fades (Simulator screenshots taken a while after the start)
    if (page("place")) {
        const auto b = world_->buildableBuildings(playerSide_);
        if (!b.empty()) placingType_ = b.size() > 2 ? b[2].type : b.front().type;
        phoneReopen_ = phoneDrawer_;
        phoneDrawer_ = false;
    }
    if (cfg_.sidebarPage == "starport") {
        if (classic_) classic_->showStarportPage();
        sidebar_->showStarport(true);
    } else if (page("upgrade")) {
        if (classic_) classic_->showUpgradePage();
        sidebar_->showUpgrades(true);
    } else if (cfg_.sidebarPage == "select-building" || cfg_.sidebarPage == "select-buildings") {
        // Screenshots of the selected-building overlay: the first / every selectable own building.
        auto& me = world_->sides()[playerSide_];
        for (int i = me.firstBuilding; i != -1; i = me.nextObject(i))
            if (g.templates.bin.buildings[me.buildings[i].type].flags & game::building_flags::kSelectable) {
                me.buildings[i].selected = true;
                if (cfg_.sidebarPage == "select-building") break;
            }
    } else if (cfg_.sidebarPage == "select-upgradable") {  // a building the UPGRADE page can upgrade
        auto& me = world_->sides()[playerSide_];
        const auto ups = world_->upgradableBuildings(playerSide_);
        for (int i = me.firstBuilding; i != -1 && !ups.empty(); i = me.nextObject(i))
            if (g.templates.bin.buildings[me.buildings[i].type].buildingGroup == ups.front().group) {
                me.buildings[i].selected = true;
                break;
            }
    }
    if (cfg_.at) {
        int vw = 0, vh = 0;
        d2k::platform::currentRenderOutputSize(r_, &vw, &vh);
        cam_.x = cfg_.at->first * 32.0f - vw / (2 * cam_.zoom);
        cam_.y = cfg_.at->second * 32.0f - vh / (2 * cam_.zoom);
    }
}

Session::~Session() {
    if (net_ && world_ && net_->session) net_->sampleFrame(world_->gameTicks(), netWaitTotalNs_ +
        (netWaitSinceNs_ ? SDL_GetTicksNS() - netWaitSinceNs_ : 0));
    writeNetReplay();  // a network game: its replay (replays/ in the user data folder)
    // The day / night cycle continues in the next game from here (Settings::cyclePhase); previews and
    // one-frame runs never write settings (App::persist_), so only played games move it.
    // The zoom carries over to the next game too (Enhanced / 3D; the Original view has no zoom).
    if (!cfg_.presetPreview && !classicUi() && ppp_ > 0)
        settings_.lastZoom = (camSmooth_.zooming() ? camSmooth_.zoomTarget() : cam_.zoom) / ppp_;  // (a zoom glide: its end)
    if (cameraLog_) std::fclose(cameraLog_);
    if (!cfg_.presetPreview && settings_.timeOfDay == Settings::TimeOfDay::Cycle && lastCycleSeconds_ > 0)
        settings_.cyclePhase = std::fmod(lastCycleSeconds_, render::cycleLength());
    // D2K_LOG_HASH: the world's state hash at the end (render-only features must not change it).
    if (std::getenv("D2K_LOG_HASH") && world_)
        SDL_Log("world hash at tick %u: %016llx", world_->gameTicks(), (unsigned long long)game::worldStateHash(*world_));
    if (classicTarget_) SDL_DestroyTexture(classicTarget_);
    if (peekTarget_) SDL_DestroyTexture(peekTarget_);
}

void Session::toGame(float& x, float& y) const {
    if (present_.w <= 0 || present_.h <= 0) return;
    x = (x - present_.x) * float(gameW_) / present_.w;
    y = (y - present_.y) * float(gameH_) / present_.h;
}

void Session::toGameEvent(SDL_Event& e) const {
    const float sx = present_.w > 0 ? float(gameW_) / present_.w : 1.0f, sy = present_.h > 0 ? float(gameH_) / present_.h : 1.0f;
    switch (e.type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: toGame(e.button.x, e.button.y); break;
    case SDL_EVENT_MOUSE_MOTION:
        toGame(e.motion.x, e.motion.y);
        e.motion.xrel *= sx;
        e.motion.yrel *= sy;
        break;
    case SDL_EVENT_MOUSE_WHEEL: toGame(e.wheel.mouse_x, e.wheel.mouse_y); break;
    default: break;
    }
}

void Session::resetPresentationTrackers() {
    groupTrackSide_ = -1;
    groupTrackTick_ = 0;
    groupSlotSamples_.clear();
    groupLastHp_.fill(0);
    groupLastCount_.fill(0);
    groupHitMs_.fill(0);
    unitLocator_ = {};
    sellingTrackSide_ = -1;
    sellingTracked_.clear();
    sellPopups_.clear();
    bannerTrackSide_ = -1;
    lastUpgrades_.fill(0);
    lastPrimaryBySlot_.fill(-1);
    buildingBanners_.clear();
    wormSeismics_.clear();
    factoryTrackSide_ = -1;
    prevYardReady_ = false;
    lastFactorySpawnTick_ = 0;
    factoryFlashes_.clear();
    wallStamps_.clear();
    placementFlash_.mask = 0;
    prevRadarOn_ = -1;
    radarBootMs_ = 0;
    minimapJumpMs_ = 0;
    lastIdleHarvCount_ = 0;
    lastIdleArmyCount_ = 0;
    prevSpecialReady_ = false;
    specialReadyMs_ = 0;
    specialReadyBanner_.clear();
    if (sidebar_) sidebar_->reset();
}

void Session::createWorld() {
    radarAlarm_ = {};
    alertLog_.clear();
    killPopups_.clear();
    promotions_.clear();
    resetPresentationTrackers();
    if (minimap_) minimap_->resetZoom();
    camBookmarks_ = {};
    toastText_.clear();
    toastUntilMs_ = 0;
    const GameData& g = *data_;
    game::Rules rules = rulesOf(g);
    // "Unit limit" (not original): chosen for new games; a loaded game keeps its own (applySave).
    rules.unlimitedObjects = settings_.unlimitedUnits;
    if (replay_) {  // a replay: the game's start (and the save it resumed), then its orders tick by tick
        world_ = makeMpWorld(g, replay_->start);
        if (!replay_->startWorld.empty()) game::loadWorldState(*world_, replay_->startWorld, replay_->startWorldVersion);
        replayPlayer_ = std::make_unique<game::ReplayPlayer>(*replay_);
    } else if (g.start.mp) {  // multiplayer (skirmish or co-op mission): the same construction on every peer
        world_ = makeMpWorld(g, *g.start.mp);
        if (g.start.mp->saveHash) {  // a resumed multiplayer save: this machine's copy over the new World
            std::string err;
            if (!loadMpSaveWorld(*world_, g.start.mpSavePath, netStartWorld_, netStartWorldVersion_, err))
                throw std::runtime_error("cannot load the saved multiplayer game: " + err);
        }
    }
    else if (g.start.skirmish)
        world_ = std::make_unique<game::World>(g.map, g.mission, g.tileAtr, g.tileData, rules, skirmishSetupOf(g));
    else
        world_ = std::make_unique<game::World>(g.map, g.mission, g.tileAtr, g.tileData, rules, playerSide_,
                                               g.playAs() ? g.missionSide : -1, g.start.sk.difficulty);
    game::World& world = *world_;
    if (world.multiplayer()) world.setViewSide(playerSide_);  // the local viewer (presentation)
    groups_.setUseWorld(!world.multiplayer());  // multiplayer: this player's own groups, never World state
    groups_.clear();
    // "Unit movement" (not original): a rule of this game (GameStart; a load overwrites it from the save).
    world.setModernMovement(g.start.movement < 0 ? settings_.modernMovement : g.start.modernMovement());
    // Veterancy (not original): single player from Options (a save overwrites it); multiplayer: the lobby rule.
    if (!world.multiplayer()) world.setVeterancy(settings_.veterancy);
    if (cfg_.battle) orderBattle(world);
    if (cfg_.selectAll) {
        // D2K_SELECT=infantry|vehicles (check): only those units, e.g. to hear each Emperor reply set.
        const char* only = std::getenv("D2K_SELECT");
        const std::string kind = only ? only : "";
        auto& me = world.sides()[playerSide_];
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) {
            const bool inf = g.templates.bin.units[me.units[i].type].isInfantry != 0;
            me.units[i].selected = kind.empty() || (kind == "infantry" ? inf : kind == "vehicles" ? !inf : true);
        }
        for (int i = me.firstBuilding; i != -1; i = me.nextObject(i)) me.buildings[i].selected = true;
    }
    if (cfg_.killX >= 0 && !std::getenv("D2K_KILL_AT_TICK")) {
        if (std::getenv("D2K_LIST_BUILDINGS"))
            for (std::size_t si = 0; si < world.sides().size(); ++si)
                for (int bi = world.sides()[si].firstBuilding; bi >= 0; bi = world.sides()[si].nextObject(bi))
                    SDL_Log("BLD side %zu type %d beh %d at %d %d", si, int(world.sides()[si].buildings[bi].type), int(world.buildingTemplate(world.sides()[si].buildings[bi]).specialBehavior), int(world.sides()[si].buildings[bi].tileX), int(world.sides()[si].buildings[bi].tileY));
        int ks = -1, ki = -1;
        if (world.buildingAt(cfg_.killX, cfg_.killY, ks, ki)) world.destroyBuilding(world.sides()[ks].buildings[ki], false);
        SDL_Log("--kill-building %d %d: %s", cfg_.killX, cfg_.killY, ks >= 0 ? "destroyed" : "no building there");
    }
    // D2K_REVEAL_AT="x y r[;x y r...]" (check): reveal circles of cells, e.g. explored ground at a map edge for the
    // shots of the ground / storm beyond the map (docs/enhanced-graphics.md "Sandstorm shroud").
    if (const char* e = std::getenv("D2K_REVEAL_AT")) {
        for (const char* p = e; p && *p;) {
            int x = 0, y = 0, r = 0;
            if (std::sscanf(p, "%d %d %d", &x, &y, &r) == 3) world.revealCircle(x, y, std::clamp(r, 0, 7));
            p = std::strchr(p, ';');
            if (p) ++p;
        }
    }
    // D2K_FLYOUT_DEMO="x y edge unitType" (check; storm-v5 review clips): a carryall brings one unit of that type to tile (x, y)
    // from the map edge (0 N, 1 E, 2 S, 3 W) and flies off again - over the map's edge into the storm.
    if (const char* e = std::getenv("D2K_FLYOUT_DEMO")) {
        int x = 0, y = 0, edge = 0, type = 0;
        if (std::sscanf(e, "%d %d %d %d", &x, &y, &edge, &type) == 4)
            world.orderCheatReinforce(playerSide_, {std::uint8_t(type)}, 0, x, y, edge);
    }
    if (("," + cfg_.sidebarPage + ",").find(",demo-base,") != std::string::npos) demoBase(world, playerSide_);
    // D2K_PREVIEW_SCENE (check): the Graphics previews' scene (a base, tanks, infantry) on this map too.
    if (cfg_.presetPreview || std::getenv("D2K_PREVIEW_SCENE")) presetPreviewScene(world, playerSide_);
    if (std::getenv("D2K_ATTACK_MOVE_DEMO"))
        attackMoveDemoScene(world, playerSide_, cfg_.at ? cfg_.at->first - 8 : 4, cfg_.at ? cfg_.at->second : 4);
    if (std::getenv("D2K_INFANTRY_DEMO")) {
        // Screenshots of the infantry size (Settings::infantryScale): full sub-cell groups - five soldiers on the five
        // spots of a cell (movement.cpp kSpotOffset) - in a row of cells at --at.
        static const int kSpot[5][2] = {{16, 21}, {23, 14}, {23, 26}, {7, 26}, {7, 14}};
        static const char* kTypes[] = {"LIGHT INF", "TROOPER", "LIGHT INF"};
        const auto& T = world.rules().templates->bin;
        const int x0 = cfg_.at ? cfg_.at->first - 1 : 4, y0 = cfg_.at ? cfg_.at->second : 4;
        for (int c = 0; c < 3; ++c) {
            int ty = -1;
            for (int i = 0; i < int(T.unitCount) && ty < 0; ++i)
                if (std::string(kTypes[c]) == T.unitNames[i]) ty = i;
            if (ty < 0) continue;
            for (const auto& sp : kSpot)
                world.addUnit(playerSide_, ty, x0 + c, y0, x0 + c, y0, sp[0] - 16, sp[1] - 16);
        }
    }
    if (const char* fd = std::getenv("D2K_FACING_DEMO"))
        facingDemoScene(world, playerSide_, fd, cfg_.at ? cfg_.at->first - 10 : 4, cfg_.at ? cfg_.at->second - 3 : 4);
    if (("," + cfg_.sidebarPage + ",").find(",demo-groups,") != std::string::npos) {
        // Screenshots of the group badges: own units into groups 1..9, 0 by type (a few per group).
        auto& me = world.sides()[playerSide_];
        for (int grp = 1; grp <= 10; ++grp) {
            int n = 0;
            for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) me.units[i].selected = 1 + (n++ / 3) % 10 == grp;
            groups_.assign(world, playerSide_, grp);
        }
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) me.units[i].selected = false;
    }
    // D2K_START_ORDERS="k:tx:ty;..." (recordings, checks): move orders for the player's k-th unit (in its list order) when
    // the game starts - e.g. a unit exploring along the storm's edge for a clip.
    if (const char* o = std::getenv("D2K_START_ORDERS")) {
        int k = 0, ox = 0, oy = 0, used = 0;
        auto& me = world.sides()[playerSide_];
        while (std::sscanf(o, "%d:%d:%d%n", &k, &ox, &oy, &used) == 3) {
            int i = me.firstUnit;
            for (int n = 0; i != -1 && n < k; ++n) i = me.nextObject(i);
            if (i != -1) world.orderMove(playerSide_, i, ox, oy);
            o += used;
            if (*o == ';') ++o;
        }
    }
    for (int t = 0; t < cfg_.ticks; ++t) {
        // --vfx-demo --ticks N: the demo's scene runs in the pre-ticks too (screenshots at a fixed tick).
        if (cfg_.vfxDemo)
            vfxDemoTick(world, cfg_.at ? cfg_.at->first * 32 : world.width() * 16, cfg_.at ? cfg_.at->second * 32 : world.height() * 16);
        if (replayPlayer_) {  // a replay (--replay FILE --ticks N --screenshot): its own orders
            if (replayPlayer_->done(world)) break;
            replayPlayer_->step(world);
        } else {
            world.tick();
        }
    }
    // Check of the build-up look (render/buildup_fx.hpp): D2K_BUILDUP=<0..1>[s] puts every building
    // at that point of its build-up (s: of its sale). Debug, before the first frame.
    if (const char* bu = std::getenv("D2K_BUILDUP")) {
        const float p = std::clamp(float(std::atof(bu)), 0.0f, 1.0f);
        const bool sell = std::strchr(bu, 's') != nullptr;
        const auto& T = world.rules().templates->bin;
        if (std::strchr(bu, 'g')) {  // g: a gallery from cell (2, 2): a row of buildings per house (sides 0..2)
            static const char* kHouse[] = {"ATREIDES ", "HARKONNEN ", "ORDOS "};
            static const char* kRow[] = {"CONSTRUCTION YARD", "REFINERY", "BARRACKS", "WIND TRAP", "HEAVY FACTORY", "PALACE"};
            // D2K_BUILDUP_AT=x,y moves the gallery; D2K_BUILDUP_ROW="REFINERY,HEAVY FACTORY" picks its buildings,
            // D2K_BUILDUP_HOUSES=n its rows (drop-in recordings, docs/3d-mode.md "Drop-in build-up").
            int gx = 2, gy = 2, houses = 3;
            if (const char* at = std::getenv("D2K_BUILDUP_AT")) std::sscanf(at, "%d,%d", &gx, &gy);
            if (const char* hs = std::getenv("D2K_BUILDUP_HOUSES")) houses = std::clamp(std::atoi(hs), 1, 3);
            std::vector<std::string> row(std::begin(kRow), std::end(kRow));
            if (const char* r = std::getenv("D2K_BUILDUP_ROW")) {
                row.clear();
                std::string s = r;
                for (std::size_t a = 0; a <= s.size();) {
                    const std::size_t e = std::min(s.find(',', a), s.size());
                    if (e > a) row.push_back(s.substr(a, e - a));
                    a = e + 1;
                }
            }
            for (int h = 0; h < houses; ++h) {
                world.sides()[std::size_t(h)].house = h;
                int x = gx;
                for (const std::string& n : row)
                    for (int ty = 0; ty < int(T.buildingCount); ++ty)
                        if (std::string(kHouse[h]) + n == T.buildingNames[ty]) {
                            world.addBuilding(h, ty, x, gy + h * 5, true, true, true);
                            x += std::max(1, int(T.buildings[ty].artWidth) / 32) + 1;
                            break;
                        }
            }
        }
        for (auto& sd : world.sides())
            for (int i = sd.firstBuilding; i >= 0; i = sd.nextObject(i)) {
                auto& b = sd.buildings[std::size_t(i)];
                const auto& bt = T.buildings[b.type];
                const int n = bt.buildupArt < formats::kMaxBuildingTypes ? T.buildupArtFrames[bt.buildupArt] : 0;
                if (n <= 0 || bt.specialBehavior == game::building_behaviour::kWall ||
                    bt.specialBehavior == game::building_behaviour::kConcrete)
                    continue;
                b.flags |= sell ? game::building_flags::kSelling : game::building_flags::kBuildup;
                b.buildupCounter = std::uint8_t(std::clamp(int(std::lround(p * 3 * n)), sell ? 1 : 0, 3 * n - 1));
                SDL_Log("D2K_BUILDUP: %s at %d %d (side %d)", T.buildingNames[b.type], b.tileX, b.tileY, b.side);
            }
    }
    snd_.reset();  // FUN_0046f980 at mission start
    if (cfg_.selectAll) unitResponse(false);  // --select: the selection answers, as after a select click
    if (models3d_) models3d_->settle();  // Assemble: the buildings that stand at the start do not assemble
    motion_.reset();
    drive_.reset();
    camSmooth_.reset();
    vmClock_ = -1;
    minimap_->rebuild(world, playerSide_);
    // Open the view on the player's first building or unit (unless --at is given).
    if (!cfg_.at) {
        const auto& me = world.sides()[playerSide_];
        int tx = -1, ty = -1;
        if (me.firstBuilding != -1) { tx = me.buildings[me.firstBuilding].tileX + 1; ty = me.buildings[me.firstBuilding].tileY + 1; }
        else if (me.firstUnit != -1) { tx = me.units[me.firstUnit].tileX(); ty = me.units[me.firstUnit].tileY(); }
        if (tx >= 0) {
            layout();
            cam_.x = tx * 32.0f - viewW_ / (2 * cam_.zoom);
            cam_.y = ty * 32.0f - viewH_ / (2 * cam_.zoom);
        }
    }
    tickAccumulator_ = 0;
    messageLog_.clear();
    placingType_ = -1;
    endSeenAt_ = 0;
    leftDown_ = dragging_ = minimapDrag_ = false;
    cursorMode_ = 0;
    snapCamera_ = true;
    orderFeedback_.clear();
    flickerClock_ = 0;
}

void Session::restart() {
    SDL_Log("Restarting %s", data_->start.map.c_str());
    createWorld();
    paused_ = false;
    tacticalPaused_ = false;
    endSeenAt_ = 0;
    replayShown_ = false;
    last_ = SDL_GetTicksNS();
}

void Session::showPausePage(const std::string& name) {
    setPaused(true);
    if (name.rfind("pause-cheats", 0) == 0 && settings_.graphics == Settings::Graphics::Original) {
        openCheats(false);
        if (name.size() > 13) cheatMenu_->setTab(name.substr(13));
        return;
    }
    if (settings_.graphics == Settings::Graphics::Original) {
        pendingPage_ = name;
        return;
    }
    if (name == "pause-adjust") {  // the live adjust mode of the options page (screenshots)
        showPauseOptions();
        openLiveAdjust();
    }
    else if (name == "pause-options" || name == "pause-options-end" || name == "pause-options-mid") {  // -end: scrolled to the bottom (the display rows), -mid: the middle (the gameplay rows' end)
        showPauseOptions();
        if (name == "pause-options-end") pauseOptionsScroll_ = 1e6f;
        if (name == "pause-options-mid") pauseOptionsScroll_ = 560.0f;
    }
    else if (name == "pause-briefing" || name == "pause-briefing-end") {  // -end: scrolled to the bottom
        if (hasBriefing()) openBriefing();
        if (name == "pause-briefing-end") briefingScroll_ = 1e6f;
    }
    else if (name == "pause-save") showPauseSlots(true);
    else if (name == "pause-load") showPauseSlots(false);
    else if (name.rfind("pause-cheats", 0) == 0) {  // pause-cheats[-money|-tech|-build|-deliver|-spawn|-toggles]
        openCheats(true);
        if (name.size() > 13) cheatMenu_->setTab(name.substr(13));
    }
}

// The in-game briefing page of this game (CInterface__Create: IG<h><n>MIS.UID), "" = none:
// skirmish (INGAME_SKIRMISH has no Briefing button).
std::string Session::recapFile() const {
    const GameStart& st = data_->start;
    int house = 0, mission = 0;
    // (campaignHouse 3 = custom missions, 4 = community campaigns: platform/community_menu.hpp)
    if (!st.skirmish && st.campaignHouse < 3 && CampaignScreens::parseCampaignMap(st.map, house, mission))
        return std::string("IG") + "AHO"[house] + std::to_string(mission) + "MIS";
    if (!st.skirmish && st.campaignHouse >= 3) {
        // Custom missions: the patch's IG<house>0MIS page with the mission's own briefing.
        const int h = std::clamp(world_->sides()[std::size_t(std::clamp(playerSide_, 0, 7))].house, 0, 2);
        return std::string("IG") + "AHO"[h] + "0MIS";
    }
    return {};
}

// The text of the RECAP page for the Enhanced pause menu: its list box's "EnterText" keys in
// order (Text.UIB in the current language: "Mission 1", then the IG_ text with the objective);
// a key without text (custom missions) is the mission's own briefing.
void Session::buildBriefing() {
    if (briefingBuilt_) return;
    briefingBuilt_ = true;
    briefingHeading_.clear();
    briefingText_.clear();
    const GameStart& st = data_->start;
    if (st.skirmish) return;
    bool usedOwn = false;
    auto add = [&](std::string t) {
        const auto blank = [](char ch) { return ch == ' ' || ch == '\n' || ch == '\r'; };
        while (!t.empty() && blank(t.back())) t.pop_back();
        std::size_t lead = 0;
        while (lead < t.size() && blank(t[lead])) ++lead;
        t.erase(0, lead);
        if (t.empty()) return;
        if (!briefingText_.empty()) briefingText_ += "\n\n";
        briefingText_ += t;
    };
    if (const std::string recap = recapFile(); !recap.empty()) {
        OriginalUi res(r_);
        res.setData(data_->dataDir, &data_->text);
        if (const formats::UilPage* p = res.page(recap)) {
            bool first = true;
            for (const auto& w : p->widgets) {
                if (w.kind != "LISTBOX") continue;
                for (const auto& c : w.commands()) {
                    if (c.rfind("EnterText ", 0) != 0) continue;
                    std::string t = uiUtf8(res.text(c.substr(10)));
                    if (t.empty() && !usedOwn) { t = st.briefing; usedOwn = true; }
                    if (first && !t.empty() && t.find('\n') == std::string::npos && t.size() < 40) briefingHeading_ = t;
                    else add(t);
                    first = false;
                }
            }
        }
    }
    if (!usedOwn && briefingText_.empty()) add(st.briefing);
}

bool Session::hasBriefing() {
    buildBriefing();
    return !briefingText_.empty();
}

void Session::ensurePages(Ui& ui) {
    if (pages_) return;
    pages_ = std::make_unique<InGamePages>(r_, ui, settings_);
    const GameStart& st = data_->start;
    pages_->setup(data_->dataDir, &data_->text, st.skirmish, recapFile(), st.briefing);
    pages_->saveGame = [this](int slot, const std::string& name, std::string& err) { return saveToSlot(slot, err, name); };
}

// HandleBattlefieldClick 0x4433a0: INGAME / INGAME_SKIRMISH over the battlefield.
void Session::drawOriginalMenu(Ui& ui) {
    ensurePages(ui);
    if (pauseOpened_ || pages_->empty()) {  // never an empty stack while paused (no way out)
        pauseOpened_ = false;
        if (pendingPage_.empty() || !pages_->openByName(pendingPage_)) pages_->openMenu();
        pendingPage_.clear();
    }
    pages_->canSave = myEndState() == game::GameEnd::None && !savesDir().empty();
    pages_->gameRunning = myEndState() == game::GameEnd::None;
    const InGameAction a = pages_->frame();
    for (const MenuSound& m : pages_->takeSounds()) uiSound(m.name.c_str());
    switch (a.kind) {
    case InGameAction::None: break;
    case InGameAction::Cheats: if (ruleCheats()) openCheats(true); break;
    case InGameAction::Resume: setPaused(false); break;
    case InGameAction::Load:
        loadSlot_ = a.slot;
        result_ = SessionResult::LoadGame;
        break;
    case InGameAction::Abort: result_ = SessionResult::QuitToMenu; break;
    case InGameAction::Restart: restart(); break;
    }
}

// Upgrade reminder (Settings::upgradeReminder): the UPGRADE button's glow this frame, 0..1 (a smooth sine, one
// breath per 1.8 s), or -1 when the reminder is off. D2K_UPGRADE_PULSE_PHASE=0..1 holds it (screenshots).
float Session::upgradePulse() const {
    if (!settings_.upgradeReminder) return -1;
    if (const char* e = std::getenv("D2K_UPGRADE_PULSE_PHASE"); e && *e) return std::clamp(float(std::atof(e)), 0.0f, 1.0f);
    return 0.5f - 0.5f * std::cos(float(SDL_GetTicks() % 1800) / 1800.0f * 6.2831853f);
}

bool Session::tacticalPauseAvailable() const {
    // Single-player only - every session is one today (no network play); a running game.
    return ruleTacticalPause() && world_ && !net_ && myEndState() == game::GameEnd::None;  // (network pause: Phase C)
}

void Session::toggleTacticalPause() {
    if (!tacticalPaused_ && !tacticalPauseAvailable()) return;
    tacticalPaused_ = !tacticalPaused_;
    tacticalToggleMs_ = SDL_GetTicks();
    tacticalWasPaused_ = tacticalPaused_;
    last_ = SDL_GetTicksNS();  // the resume starts from the held phase (update() takes no dt for the pause)
    SDL_Log("Tactical pause %s (tick %u)", tacticalPaused_ ? "on" : "off", world_->gameTicks());
}

void Session::setPaused(bool p) {
    if (p && !paused_) { pauseOpened_ = true; pauseOptions_ = false; liveAdjust_ = false; pauseSlots_ = 0; pauseBriefing_ = false; }
    paused_ = p;
    attackMoveArmed_ = patrolArmed_ = false;
    leftDown_ = dragging_ = minimapDrag_ = false;
    last_ = SDL_GetTicksNS();
}

game::GameEnd Session::endState() const { return myEndState(); }

bool Session::ruleExtendedQueue() const {
    return mpGame() ? (world_->mpRules() & game::mp_rules::kExtendedQueue) != 0 : settings_.extendedQueue();
}
bool Session::ruleBuildPlans() const {
    return mpGame() ? (world_->mpRules() & game::mp_rules::kBuildPlans) != 0 : settings_.extendedQueue();
}

// Build plans (not original; game/build_plans.cpp): a click on the icon of the building the yard is making
// (not ready, not on hold - the original does nothing then) starts plan placement for it.
void Session::buildingIconClick(int type) {
    game::World& world = *world_;
    const game::QueueState q = world.buildingQueue(playerSide_);
    if (ruleBuildPlans() && !phone_ && !classicUi() && q.active && q.type == type && !q.ready && !q.onHold) {
        placingType_ = type;
        planPlacing_ = true;
        cursorMode_ = 0;
        return;
    }
    world.orderBuildBuilding(playerSide_, type);
}

// Wall lines (not original; game/build_plans.cpp): with build plans on, a ready wall can be dragged.
bool Session::wallLineAllowed() const {
    return placingType_ >= 0 && !planPlacing_ && ruleBuildPlans() && !classicUi() &&
           data_->templates.bin.buildings[placingType_].specialBehavior == game::building_behaviour::kWall;
}

// The cells from the drag start to (x1, y1): a straight row or column along the longer side, 32 at most.
std::vector<std::pair<int, int>> Session::wallLine(int x1, int y1) const {
    std::vector<std::pair<int, int>> v;
    const int dx = x1 - wallDragX_, dy = y1 - wallDragY_;
    const bool across = std::abs(dx) >= std::abs(dy);
    const int n = std::min(31, across ? std::abs(dx) : std::abs(dy));
    const int sx = across ? (dx > 0 ? 1 : -1) : 0, sy = across ? 0 : (dy > 0 ? 1 : -1);
    for (int i = 0; i <= n; ++i) {
        const std::pair<int, int> c{wallDragX_ + sx * i, std::max(1, wallDragY_ + sy * i)};  // (the row clamp: one cell once)
        if (std::find(v.begin(), v.end(), c) == v.end()) v.push_back(c);
    }
    return v;
}

// The release: the ready wall goes on the first cell it can (the original rule), every other cell of
// the line becomes a repeat plan the yard builds next, one after another.
void Session::finishWallLine(int x1, int y1) {
    wallDrag_ = false;
    if (placingType_ < 0) return;
    game::World& world = *world_;
    const int side = playerSide_, type = placingType_;
    const auto line = wallLine(x1, y1);
    int placed = -1;
    for (int i = 0; i < int(line.size()) && placed < 0; ++i)
        if (world.canPlaceBuilding(side, type, line[std::size_t(i)].first, line[std::size_t(i)].second) &&
            world.orderPlaceBuilding(side, type, line[std::size_t(i)].first, line[std::size_t(i)].second))
            placed = i;
    if (placed < 0) {
        mentatSpeech("CANTBUILD", true);
        return;
    }
    for (int i = 0; i < int(line.size()); ++i)
        if (i != placed) world.orderBuildPlan(side, type, line[std::size_t(i)].first, line[std::size_t(i)].second, true, true);
    const Uint64 stampNow = SDL_GetTicks();
    placementFlash_ = {line[std::size_t(placed)].first, std::max(1, line[std::size_t(placed)].second), 1u, stampNow};
    wallStamps_.clear();
    wallStamps_.reserve(line.size());
    for (int i = 0; i < int(line.size()); ++i) {
        const Uint64 delay = Uint64(std::min(i, 24)) * 36u;
        wallStamps_.push_back({line[std::size_t(i)].first, std::max(1, line[std::size_t(i)].second), i == placed, stampNow + delay});
    }
    placingType_ = -1;
}

bool Session::rulePatrol() const {
    return ruleAttackMove() && (!mpGame() || (world_->mpRules() & game::mp_rules::kPatrol) != 0);
}

bool Session::ruleAttackMove() const {
    return mpGame() ? (world_->mpRules() & game::mp_rules::kAttackMove) != 0 : settings_.attackMove;
}
bool Session::ruleCheats() const { return !mpGame() && settings_.cheats; }  // never in multiplayer
bool Session::ruleTacticalPause() const {
    return mpGame() ? (world_->mpRules() & game::mp_rules::kTacticalPause) != 0 : settings_.tacticalPause;
}
int Session::ruleTicksPerSecond() const {
    return data_->start.mp ? Settings::gameTicksPerSecond(data_->start.mp->gameSpeed) : settings_.ticksPerSecond();
}
game::GameEnd Session::myEndState() const {
    return mpGame() ? world_->gameEndState(playerSide_) : world_->gameEndState();
}

void Session::cycleViewSide() {
    if (!mpGame()) return;
    for (int k = 1; k <= game::kMaxSides; ++k) {
        const int s = (playerSide_ + k) % game::kMaxSides;
        if (!world_->isHuman(s)) continue;
        for (auto& side : world_->sides()) {  // selection is per viewer: start the new view clean
            for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) side.units[i].selected = false;
            for (int i = side.firstBuilding; i != -1; i = side.nextObject(i)) side.buildings[i].selected = false;
        }
        radarAlarm_ = {};
        alertLog_.clear();
        killPopups_.clear();  // (per-side effects: another side's slots)
        promotions_.clear();
        resetPresentationTrackers();
        camBookmarks_ = {};
        toastText_.clear();
        toastUntilMs_ = 0;
        playerSide_ = s;
        world_->setViewSide(s);
        mapRenderer_->playerSide = playerSide_;
        minimap_->rebuild(*world_, playerSide_);
        placingType_ = -1;
        SDL_Log("Multiplayer: now viewing side %d", s);
        return;
    }
}

game::ScoreInput Session::scoreInput() const {
    game::ScoreInput in;
    for (int i = 0; i < game::kMaxSides; ++i) {
        const game::Side& s = world_->sides()[static_cast<std::size_t>(i)];
        in.sides[i] = {s.participates, s.house, s.unitsLost, s.buildingsLost, s.spiceHarvested,
                       s.unitsKilled, s.buildingsKilled, std::max(0, world_->playerColor(i))};
    }
    in.mySide = playerSide_;
    in.myHouse = std::clamp(world_->sides()[static_cast<std::size_t>(std::clamp(playerSide_, 0, game::kMaxSides - 1))].house, 0, 2);
    in.lost = endState() == game::GameEnd::Lost;
    return in;
}

bool Session::saveToSlot(int slot, std::string& error, const std::string& name) {
    game::SaveMeta m = saveMetaOf(data_->start, playerSide_);
    if (!name.empty()) m.name = name;
    m.savedAt = static_cast<std::int64_t>(std::time(nullptr));
    m.cameraX = cam_.x;
    m.cameraY = cam_.y;
    m.cameraZoom = cam_.zoom / ppp_;  // in points: the same view at either render resolution
    m.gameTicks = world_->gameTicks();
    for (const LogLine& l : messageLog_) m.messages.push_back({l.text, l.until});
    if (!writeSaveSlot(slot, game::writeSaveFile(m, *world_), error)) return false;
    mentatSpeech("GAMESAVED", true);  // FUN_00474e20
    toastText_ = render::tr("GAME SAVED");
    toastSinceMs_ = SDL_GetTicks();
    toastUntilMs_ = toastSinceMs_ + 1700;
    SDL_Log("Saved %s (tick %u) to %s", m.name.c_str(), m.gameTicks, slotPath(slot).c_str());
    return true;
}

void Session::applySave(const game::SaveMeta& meta, std::span<const std::uint8_t> worldSection) {
    radarAlarm_ = {};
    alertLog_.clear();
    killPopups_.clear();
    promotions_.clear();
    resetPresentationTrackers();
    camBookmarks_ = {};
    toastText_.clear();
    toastUntilMs_ = 0;
    game::loadWorldState(*world_, worldSection, meta.version);
    groups_.setUseWorld(!world_->multiplayer());
    groups_.clear();  // (single player: the groups come with the save, in Unit::groupId)
    if (models3d_) models3d_->settle();  // Assemble: a loaded game's buildings stand finished
    if (world_->multiplayer()) world_->setViewSide(playerSide_);  // the viewer stays (multiplayer)
    else playerSide_ = world_->mySide();
    mapRenderer_->playerSide = playerSide_;
    cam_.x = meta.cameraX;
    cam_.y = meta.cameraY;
    if (meta.cameraZoom > 0.1f && settings_.enhanced()) cam_.zoom = meta.cameraZoom * ppp_;
    motion_.reset();
    drive_.reset();
    camSmooth_.reset();
    vmClock_ = -1;
    snapCamera_ = true;
    minimap_->rebuild(*world_, playerSide_);
    tickAccumulator_ = 0;
    messageLog_.clear();
    placingType_ = -1;
    cursorMode_ = 0;
    endSeenAt_ = 0;
    leftDown_ = dragging_ = minimapDrag_ = false;
    orderFeedback_.clear();
    last_ = SDL_GetTicksNS();
    snd_.reset();                       // FUN_0046f980 (LoadGame 0x4418b0)
    mentatSpeech("GAMELOADED", true);   // Game__MainLoopFrame 0x448bfa after a load
    SDL_Log("Loaded %s at tick %u (side %d)", meta.name.c_str(), world_->gameTicks(), playerSide_);
}

void Session::previewCamera(float x, float y, float zoom, float tiltDeg, float yawDeg) {
    layout();
    if (!classicUi()) cam_.zoom = zoom;
    camTilt_ = render3d::radians(std::clamp(tiltDeg, 0.0f, 66.0f));
    camYaw_ = render3d::radians(yawDeg);
    cam_.x = x - viewW_ / (2 * cam_.zoom);
    cam_.y = y - viewH_ / (2 * cam_.zoom);
    if (!r3d_) clampCamera(cam_, data_->scenario, viewW_, viewH_, cameraBeyond());
    snapCamera_ = true;
}

void Session::previewTick() {
    motion_.beforeTick(*world_);
    world_->tick();
    world_->clearMessages();
    tickAccumulator_ = 0;
}

SDL_Rect Session::battlefieldRect() const {
    if (classicUi()) {
        const SDL_Rect bf = classic_->battlefield();
        const float k = gameW_ > 0 ? present_.w / float(gameW_) : 1.0f;
        return SDL_Rect{int(present_.x + bf.x * k), int(present_.y + bf.y * k), int(bf.w * k), int(bf.h * k)};
    }
    return SDL_Rect{0, mapTop_, viewW_, viewH_};
}

// D2K_UNIT_DUMP=<file> (debug, not original): with --load N --ticks M, writes every ground unit's
// state every D2K_UNIT_DUMP_EVERY ticks (default 1; 0 = only before and after) as CSV.
static void dumpUnits(const game::World& w, std::FILE* f) {
    for (int s = 0; s < game::kMaxSides; ++s) {
        const game::Side& side = w.sides()[static_cast<std::size_t>(s)];
        for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
            const game::Unit& u = side.units[static_cast<std::size_t>(i)];
            std::fprintf(f, "%u,%d,%d,%d,%d,%d,%d,%d,%d,%.2f,%.2f,%d,%d,%d,%d,%d,%d,%.4f,%d,%d,%d,%d,%d,%d,%d,%.4f,%d,%d,%d,%d,%d,%d,%d,%.4f,%d,%d,%u,%x,%d\n",
                         w.gameTicks(), s, i, u.type, static_cast<int>(u.state), u.health, u.tileX(), u.tileY(),
                         u.facing, u.posX / 65536.0, u.posY / 65536.0, u.targetX, u.targetY, u.blockToX, u.blockToY,
                         u.posSteps, u.posStepsMax, u.speed / 65536.0, u.routeMode, u.routeSteps,
                         u.routeRetryDelay, static_cast<int>(u.routeBlocked), u.mm.heading, u.mm.goalTileX,
                         u.mm.goalTileY, u.mm.speed / 65536.0, u.mm.wpCount, u.mm.wpIndex, u.mm.stall, u.mm.repath,
                         u.mm.flags, u.enemyIndex, static_cast<int>(u.byte29), w.unitTemplate(u).speed / 65536.0,
                         static_cast<int>(w.unitTemplate(u).speedType), static_cast<int>(w.unitTemplate(u).hitPoints),
                         w.cell(u.tileX(), u.tileY()).flags, u.flags, static_cast<int>(u.oldState));
        }
    }
}

void Session::runTicks(int n) {
    std::FILE* dump = nullptr;
    int every = 1;
    // D2K_FORCE_MOVEMENT=original (debug, test runs only): continue a Modern save under the Original
    // rules - every modern vehicle is put back on its cell's centre at rest (no step in progress, its
    // modern state cleared), then the original MoveUnit drives it. For original-vs-Modern comparisons.
    if (const char* fm = std::getenv("D2K_FORCE_MOVEMENT"); fm && std::string(fm) == "original" && world_->modernMovement()) {
        for (game::Side& side : world_->sides())
            for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
                game::Unit& u = side.units[static_cast<std::size_t>(i)];
                if (!world_->isModernVehicle(u)) continue;
                u.posX = (u.blockFromX * 32 + 16) << 16;
                u.posY = (u.blockFromY * 32 + 16) << 16;
                u.blockToX = u.blockFromX;
                u.blockToY = u.blockFromY;
                u.posSteps = u.posStepsMax = 0;
                u.routeSteps = 0;
                u.mm = game::ModernMotion{};
            }
        world_->setModernMovement(false);
        std::fprintf(stderr, "movement forced to Original\n");
    }
    if (const char* p = std::getenv("D2K_UNIT_DUMP"); p && *p) {
        dump = std::fopen(p, "w");
        if (const char* e = std::getenv("D2K_UNIT_DUMP_EVERY")) every = std::atoi(e);
        if (dump) std::fprintf(dump, "tick,side,idx,type,state,hp,tx,ty,facing,px,py,tgx,tgy,btx,bty,steps,stepsMax,speed,rmode,rsteps,rdelay,rblocked,mmHead,mmGx,mmGy,mmSpeed,wpN,wpI,stall,repath,mmFlags,enemy,b29,tSpeed,sType,maxHp,cflags,uflags,old\n");
        for (int sd = 0; dump && sd < game::kMaxSides; ++sd)
            std::fprintf(stderr, "unit dump: side %d house %d\n", sd, world_->sides()[static_cast<std::size_t>(sd)].house);
        if (const formats::Templates* tp = world_->rules().templates; dump && tp)
            for (int ty = 0; ty < static_cast<int>(tp->bin.unitCount); ++ty)
                std::fprintf(stderr, "unit type %d %s\n", ty, tp->unitName(ty).c_str());
        // D2K_CELL_DUMP="x0:y0:x1:y1" prints those cells' flags (debug).
        if (const char* c = std::getenv("D2K_CELL_DUMP")) {
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (std::sscanf(c, "%d:%d:%d:%d", &x0, &y0, &x1, &y1) == 4)
                for (int y = y0; y <= y1; ++y) {
                    std::fprintf(stderr, "cells y=%2d:", y);
                    for (int x = x0; x <= x1; ++x) std::fprintf(stderr, " %08x", world_->cell(x, y).flags);
                    std::fprintf(stderr, "\n");
                }
        }
        if (dump) dumpUnits(*world_, dump);
        // D2K_UNIT_ORDERS="side:idx:tx:ty;..." move orders given before the ticks (debug).
        if (const char* o = std::getenv("D2K_UNIT_ORDERS")) {
            int sd = 0, ix = 0, ox = 0, oy = 0, used = 0;
            while (std::sscanf(o, "%d:%d:%d:%d%n", &sd, &ix, &ox, &oy, &used) == 4) {
                world_->orderMove(sd, ix, ox, oy);
                o += used;
                if (*o == ';') ++o;
            }
        }
    }
    for (int t = 0; t < n; ++t) {
        world_->tick();
        if (dump && every > 0 && (t + 1) % every == 0) dumpUnits(*world_, dump);
    }
    if (dump) {
        if (every <= 0) dumpUnits(*world_, dump);
        std::fclose(dump);
    }
    motion_.reset();
    drive_.reset();
    camSmooth_.reset();
    vmClock_ = -1;
    minimap_->rebuild(*world_, playerSide_);
}

void Session::syncGraphics() {
    if (appliedGraphics_ == settings_.graphics) {
        syncVisuals();
        sync3d();
        return;
    }
    // Enhanced: Scale2x-upscaled sprites and tiles with smooth filtering and the modern panel.
    // Original: pixel-exact sprites, the original selection overlay and sidebar.
    appliedGraphics_ = settings_.graphics;
    const bool enhanced = settings_.enhanced();
    sprites_->setHq(enhanced);
    atlas_ = std::make_unique<render::TileAtlas>(r_, data_->tiles, enhanced);
    mapRenderer_->setAtlas(*atlas_);
    mapRenderer_->classicSelection = !enhanced;
    mapRenderer_->healthBars = static_cast<int>(settings_.healthBars);
    cursorMode_ = 0;
    placingType_ = -1;
    leftDown_ = dragging_ = minimapDrag_ = false;
    // The zoom of the last played game (Settings::lastZoom), unless --zoom asked for another; previews and
    // one-frame runs never load saved settings, so lastZoom is 0 there.
    const float startZoom = !cfg_.presetPreview && cfg_.zoom == 1.0f && settings_.lastZoom > 0.1f
                                ? std::clamp(settings_.lastZoom, render::kMinZoom, render::kMaxZoom3D) : cfg_.zoom;
    if (enhanced) cam_.zoom = startZoom * ppp_;
    // The two modes have separate pause menus (modern Ui pages / the original page stack). The
    // pause frame that consumed pauseOpened_ was the other mode's, so the original page stack
    // would stay empty: nothing drawn, no Resume, the game stuck paused (the reported hang after
    // switching Enhanced -> Original in the pause options). Open the new mode's menu afresh.
    pauseOpened_ = paused_;
    pauseOptions_ = false;
    liveAdjust_ = false;
    pauseSlots_ = 0;
    pauseBriefing_ = false;
    SDL_Log("Graphics: %s", Settings::graphicsName(settings_.graphics));
    appliedArtPack_ = enhanced ? "upscaled" : "";  // the textures just built
    appliedTerrainKey_ = enhanced ? "hq|" : "classic";
    syncVisuals();
    sync3d();
    // 3D zooms closer than 2D (render::maxZoom): leaving 3D brings a close zoom back into the 2D range.
    if (enhanced) cam_.zoom = std::min(cam_.zoom, render::maxZoom(r3d_ != nullptr) * ppp_);
    snapCamera_ = true;
    // The classic view's original-graphics resources live only while Enhanced / 3D is active.
    peekHeld_ = peekToggled_ = false;
    if (!enhanced) {
        peekMap_.reset();
        peekSprites_.reset();
        peekAtlas_.reset();
    } else if (classicPeekAvailable()) {
        ensureClassicPeek();
    }
}

render::Hdr* Session::hdrIfOn() {
    if (!settings_.hdr || appliedGraphics_ == Settings::Graphics::Original) return nullptr;
    // Direct3D 12 (SDL 3.4.20): the half-float lighting composite of Enhanced breaks like the 3D scene does
    // (a black battlefield with modern lighting) - 8-bit lighting there (render3d::gpuHdrOk).
    if (!render3d::gpuHdrOk()) return nullptr;
    if (!hdr_) hdr_ = std::make_unique<render::Hdr>(r_);
    return hdr_->available() ? hdr_.get() : nullptr;
}

void Session::sync3d() {
    const bool want = appliedGraphics_ == Settings::Graphics::ThreeD;
    if (!want) {
        r3d_.reset();
        return;
    }
    // Quality (MSAA, anisotropy, HDR scene): the pipelines depend on it - a change rebuilds the 3D renderer.
    render3d::Renderer3D::Quality q;
    q.msaa = settings_.msaa;
    q.aniso = settings_.aniso;
    q.hdr = hdrIfOn() != nullptr;
    if (r3d_ && !(r3d_->quality() == q)) {
        SDL_Log("Graphics: 3D quality changed - rebuilding the 3D renderer");
        r3d_.reset();
    }
    // A GPU failure since the 3D renderer was made (a failed submission: device lost / out of memory, issue #3) or
    // model pipelines that failed to create: Enhanced for the rest of this game, said once on screen.
    if (r3d_ && (render3d::gpuFailures() > gpuFailuresAt3d_ || (models3d_ && models3d_->pipelinesFailed()))) {
        const std::string why = models3d_ && models3d_->pipelinesFailed() ? std::string("the 3D model shaders failed to load on this GPU")
                                                                          : render3d::gpuFailureText();
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Graphics: 3D stopped (%s) - showing the Enhanced battlefield instead", why.c_str());
        r3d_.reset();
        threeDFailed_ = true;
        notice_ = render::trf("Graphics: 3D stopped working on this GPU (%s). This game continues with the Enhanced "
                              "battlefield; Options > Graphics can switch to Enhanced for good.",
                              why.c_str());
        snapCamera_ = true;
        return;
    }
    if (!r3d_ && !threeDFailed_) {
        r3d_ = render3d::Renderer3D::create(r_, *sprites_, data_->templates, q);
        gpuFailuresAt3d_ = render3d::gpuFailures();
        if (!r3d_) {
            threeDFailed_ = true;
            SDL_Log("Graphics: 3D is not available here - showing the Enhanced battlefield instead");
            notice_ = render::tr("Graphics: 3D is not available on this GPU (see opend2k.log). Showing the Enhanced "
                                 "battlefield instead.");
        }
        snapCamera_ = true;
    }
    if (r3d_) r3d_->setAtlas(*atlas_);
    syncModels();
}

// Graphics: 3D "3D models" (Settings::models3d, docs/3d-models.md): (re)load the PS1 disc's
// models or the 3D art pack's glTF files when the choice changes; types without a model (and failures)
// are billboards of the 3D art pack's redesigned frames (syncVisuals) - with the PS1 models, of the
// ORIGINAL sprites (originalSprites_, Renderer3D::objectSprite).
void Session::syncModels() {
    if (!r3d_) return;
    // (Also "Infantry: Original sprites", Settings::infantry3d: the soldiers are billboards of those same sprites.)
    const bool wantOriginal = settings_.models3d == Settings::Models3D::Ps1 || infantrySprites3d();
    if (wantOriginal && !originalSprites_) {
        originalSprites_ = std::make_unique<render::SpriteCache>(r_, data_->sprites, data_->colours);
        originalSprites_->setHq(true);
    }
    r3d_->setOriginalSprites(wantOriginal ? originalSprites_.get() : nullptr);
    // The models a game needs depend on its world (render3d::ModelRenderer::wantedFor): read once it exists.
    if (!world_) {
        modelsAfterWorld_ = true;
        return;
    }
    using M = Settings::Models3D;
    const M src = settings_.models3d;
    // The pack folders: file system lookups (ArtPack::searchDirs, directory scans), so only when the choice
    // changes - this runs every frame (they cost ~1 ms a frame and spiked to 15 ms on a slow disk).
    const std::string packKey = std::string(Settings::models3dName(src)) + "|" + settings_.modelPack + (settings_.reimagined ? "|r" : "");
    if (packKey != modelPackKey_) {
        modelPackKey_ = packKey;
        modelPackPath_ = src == M::New ? render3d::ModelRenderer::packPath(settings_.modelPack) : std::string();
        // Reimagined look: the Reimagined model pack (artpacks/models-reimagined) over the 3D art pack's models
        // (docs/3d-models.md "Reimagined models"); without it, or with Reimagined off, the models as before.
        modelOverlayPath_.clear();
        if (src == M::New && settings_.reimagined && !modelPackPath_.empty()) {
            modelOverlayPath_ = render3d::ModelRenderer::packPath(render3d::ModelRenderer::kReimaginedPack);
            if (modelOverlayPath_ == modelPackPath_) modelOverlayPath_.clear();
        }
    }
    const std::string& pack = modelPackPath_;
    const std::string& overlay = modelOverlayPath_;
    std::string key = std::string(Settings::models3dName(src)) + "|" + (src == M::Ps1 ? settings_.ps1Image : pack);
    if (!overlay.empty()) key += "|" + overlay;
    if (key == appliedModels_ && models3d_) {
        r3d_->setModelHook(models3d_.get());  // a re-created Renderer3D
        return;
    }
    const auto rs = src == M::Ps1 ? render3d::ModelRenderer::Source::Ps1 : render3d::ModelRenderer::Source::Pack;
    if (asyncModels_) {
        if (modelsJob_.valid() && modelsJobKey_ != key) modelsJob_.wait(), modelsJob_ = {};  // a stale choice: dropped
        if (!modelsJob_.valid()) {
            if (src == M::New && pack.empty()) SDL_Log("3D models: no model pack found (artpacks/<name>/models)");
            modelsJobKey_ = key;
            r3d_->setModelHook(nullptr);  // billboards until the models are in
            modelsJob_ = std::async(std::launch::async, [t = &data_->templates, c = &data_->colours, ma = &data_->modArt, rs,
                                                         ps1 = settings_.ps1Image, pack, overlay,
                                                         want = render3d::ModelRenderer::wantedFor(data_->templates, *world_),
                                                         caps = render3d::modelTextureCaps(render3d::gpuDeviceOf(r_))] {
                const Uint64 t0 = SDL_GetTicks();
                auto m = std::make_unique<render3d::ModelRenderer>(*t, *c);
                m->setModelKeys(ma->unitKeyName, ma->unitKeyGroup, ma->buildingKeyName, ma->buildingKeyGroup);  // (as below)
                m->setOverlayPack(overlay);
                m->setTextureCaps(caps);
                m->setWanted(want);
                m->load(rs, ps1, pack);
                SDL_Log("3D models: %d unit + %d building models read in %llu ms (background)", m->unitModels(), m->buildingModels(),
                        (unsigned long long)(SDL_GetTicks() - t0));
                return std::make_shared<std::unique_ptr<render3d::ModelRenderer>>(std::move(m));
            });
            return;
        }
        if (modelsJob_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        models3d_ = std::move(*modelsJob_.get());  // valid() is false from here
        models3d_->upload(render3d::gpuDeviceOf(r_));
        appliedModels_ = key;
        r3d_->setModelHook(models3d_.get());
        snapCamera_ = true;
        logModelCoverage();
        return;
    }
    appliedModels_ = key;
    if (!models3d_) {
        models3d_ = std::make_unique<render3d::ModelRenderer>(data_->templates, data_->colours);
        // A community campaign's templates: models by the matching base type; its own art: no model
        // (billboards of its sprites; render/mod_art.hpp).
        const render::ModArt& ma = data_->modArt;
        models3d_->setModelKeys(ma.unitKeyName, ma.unitKeyGroup, ma.buildingKeyName, ma.buildingKeyGroup);
    }
    if (src == M::New && pack.empty()) SDL_Log("3D models: no model pack found (artpacks/<name>/models)");
    const Uint64 t0 = SDL_GetTicks();
    models3d_->setOverlayPack(overlay);
    models3d_->setTextureCaps(render3d::modelTextureCaps(render3d::gpuDeviceOf(r_)));
    models3d_->setWanted(render3d::ModelRenderer::wantedFor(data_->templates, *world_));
    models3d_->load(rs, settings_.ps1Image, pack);
    SDL_Log("3D models: %d unit + %d building models read in %llu ms", models3d_->unitModels(), models3d_->buildingModels(),
            (unsigned long long)(SDL_GetTicks() - t0));
    render::mem::checkpoint("3D models read");
    models3d_->upload(render3d::gpuDeviceOf(r_));
    r3d_->setModelHook(models3d_.get());
    snapCamera_ = true;
    logModelCoverage();
}

// Which unit / building types have no model and so stand as billboards of the 3D art pack's frames
// (docs/3d-mode.md "Objects"): a summary line, and with D2K_3D_COVERAGE=1 one line per such type.
void Session::logModelCoverage() const {
    const auto& T = data_->templates;
    const render::ArtPack* art = sprites_->artPack();
    const char* e = std::getenv("D2K_3D_COVERAGE");
    const bool each = e && e[0] == '1';
    int noModel = 0, noArt = 0, campaign = 0;
    const render::ModArt& ma = data_->modArt;
    const bool original = models3d_->originalFallback();  // PS1 models: the original sprites (Renderer3D::objectSprite)
    auto note = [&](const char* kind, int type, const char* name, int frame) {
        ++noModel;
        if (original) {
            if (each) SDL_Log("3D coverage: %s %d %s: no model, billboard of the original sprite", kind, type, name);
            return;
        }
        const bool has = art && frame >= 0 && art->hasFrame(frame);
        // (Renderer3D::objectSprite: a type / frame of a campaign's own art is its sprite's billboard)
        const bool own = !has && ma.active && (ma.ownFrame(frame) || (kind[0] == 'b' ? ma.touchedBuilding(type) : ma.touchedUnit(type)));
        if (own) ++campaign;
        else if (!has) ++noArt;
        if (each)
            SDL_Log("3D coverage: %s %d %s: no model, %s", kind, type, name,
                    has ? "billboard of the redesigned frame" : own ? "billboard of the campaign's own sprite"
                                                                : "no redesigned frame either (not drawn)");
    };
    for (int i = 0; i < int(T.bin.unitCount) && i < formats::kMaxUnitTypes; ++i) {
        const auto& u = T.bin.units[i];
        if (models3d_->hasUnitModel(i) || u.specialBehavior == 5) continue;  // (sandworms draw no sprite)
        const int a = u.unitArt;
        note("unit", i, T.bin.unitNames[i], a >= 0 && a < formats::kMaxUnitArt ? T.unitArtFirstFrame[std::size_t(a)] : -1);
    }
    for (int i = 0; i < int(T.bin.buildingCount) && i < formats::kMaxBuildingTypes; ++i) {
        if (models3d_->hasBuildingModel(i) || T.bin.buildings[i].specialBehavior == game::building_behaviour::kConcrete)
            continue;  // (concrete becomes cells, never an object)
        const int a = T.bin.buildings[i].buildingArt;
        note("building", i, T.bin.buildingNames[i],
             a >= 0 && a < formats::kMaxBuildingArt ? T.buildingArtFirstFrame[std::size_t(a)] + 1 : -1);
    }
    if (original) SDL_Log("3D coverage: %d unit / building types without a PS1 model: billboards of the original sprites", noModel);
    else
        SDL_Log("3D coverage: %d unit / building types without a model, %d of them without a redesigned frame (art: %s)", noModel,
                noArt, art ? art->folder().c_str() : "none");
    if (campaign) SDL_Log("3D coverage: %d types drawn with the campaign's own sprites (render/mod_art.hpp)", campaign);
}

// World beyond the map (Graphics: 3D, Reimagined; docs/3d-mode.md): is it shown - the 3D camera may then
// scroll kSurroundScroll past the map's edges.
// Enhanced 2D with the Sandstorm shroud: the camera may scroll past the map's edges (clampCamera); Black shroud and
// Graphics: Original keep the original clamp.
bool Session::cameraBeyond() const {
    return !r3d_ && !classicUi() && settings_.sandstormShroud() && !std::getenv("D2K_SANDSTORM_OFF");
}

// The point lies on the storm beyond the map (2D only; 3D has its own picking): clicks there do nothing.
bool Session::beyondMap(float sx, float sy) const {
    if (view3d() || !world_) return false;
    const float wx = cam_.x + sx / cam_.zoom, wy = cam_.y + sy / cam_.zoom;
    return wx < 0 || wy < 0 || wx >= world_->width() * 32.0f || wy >= world_->height() * 32.0f;
}

bool Session::surroundWanted() const {
    static const bool off = std::getenv("D2K_SURROUND_OFF") != nullptr;
    return view3d() && settings_.reimagined && settings_.mapSurroundings && !off &&
           settings_.terrain3d == Settings::Terrain3D::Faithful;
}

// Realistic grade (Graphics: 3D, Reimagined; docs/3d-mode.md "Realistic grade"): is it shown?
// Shroud reveal dissolve (docs/enhanced-graphics.md "Soft shroud"): with Shroud = Soft, newly
// revealed cells fade in over real frame time; it keeps running through the tactical pause and the
// pause menu (nothing new is revealed there, so a running fade simply finishes). Classic shroud
// and Original graphics: at once. D2K_SHROUD_FADE_OFF=1 turns it off (comparisons).
bool Session::shroudFadeWanted() const {
    static const bool off = std::getenv("D2K_SHROUD_FADE_OFF") != nullptr;
    return !off && appliedGraphics_ != Settings::Graphics::Original && settings_.shroud == Settings::Shroud::Soft;
}

bool Session::naturalGradeWanted() const {
    static const bool off = std::getenv("D2K_GRADE_OFF") != nullptr;
    return view3d() && settings_.reimagined && settings_.naturalGrade && !off &&
           settings_.terrain3d == Settings::Terrain3D::Faithful;
}

// A red cross where a click (or the moving pointer) lies on the land beyond the map. Feedback only: the
// click's own handling (orders, selection, placement) is not touched.
void Session::markOutside(float sx, float sy, bool click) {
    const render3d::Renderer3D* v = view3d();
    if (!v || !v->ready() || !v->surroundActive() || paused_) return;
    float wx = 0, wy = 0;
    if (!v->outsidePoint(sx, sy, wx, wy)) return;
    if (click) orderFeedback_.addOutside(wx, wy);
    else orderFeedback_.hoverOutside(wx, wy);
}

void Session::screenToWorld(float sx, float sy, float& wx, float& wy, bool units) const {
    // Units are picked where they are drawn (interpolated / eased, render::MotionInterpolator), and
    // the point is then moved by that unit's drawn -> simulated offset (Enhanced / 3D).
    const bool drawn = units && pickDrawn();
    if (view3d() && view3d()->ready()) {
        if (drawn) motion_.applyDrawn(*world_);
        const bool hit = units ? view3d()->pick(*world_, sx, sy, wx, wy) : view3d()->screenToGround(sx, sy, wx, wy);
        if (drawn) motion_.restoreDrawn(*world_);
        if (hit) {
            if (drawn) motion_.toSim(*world_, wx, wy);
            return;
        }
    }
    wx = cam_.x + sx / cam_.zoom;
    wy = cam_.y + sy / cam_.zoom;
    if (units && !view3d() && infantryScaleDrawn() > 1.0f) {  // infantry drawn bigger: picked where drawn
        if (drawn) motion_.applyDrawn(*world_);
        snapToDrawnInfantry(wx, wy);
        if (drawn) motion_.restoreDrawn(*world_);
    }
    if (drawn) motion_.toSim(*world_, wx, wy);
}

// A selection box keeps its start point on the battlefield while the view scrolls (owner 2026-11-14:
// the box moved with the map): the anchor is a ground point, mapped back to the screen each frame.
void Session::refreshBoxAnchor() {
    if (!leftDown_) return;
    float sx = 0, sy = 0;
    if (view3d() && view3d()->ready()) {
        if (view3d()->worldToScreen(leftWX_, leftWY_, 0, sx, sy)) leftX_ = sx, leftY_ = sy;
        return;
    }
    leftX_ = (leftWX_ - cam_.x) * cam_.zoom;
    leftY_ = (leftWY_ - cam_.y) * cam_.zoom;
}

void Session::panView(float dx, float dy, bool keepSpeed) {
    if (view3d()) {
        const float yaw = view3d()->camera().pose().yaw, c = std::cos(yaw), s = std::sin(yaw);
        const float x = c * dx - s * dy, y = s * dx + c * dy;
        dx = x;
        dy = y;
        // Slide along a map edge at the asked speed (issue #19): the clamp below only ever removes the blocked axis.
        render::PanRange rx, ry;
        camera3dCentreRange(rx, ry);
        const float hw = viewW_ / (2 * cam_.zoom), hh = viewH_ / (2 * cam_.zoom);
        render::slidePan(dx, dy, cam_.x + hw, cam_.y + hh, rx, ry, keepSpeed, dx, dy);
    }
    cam_.x += dx;
    cam_.y += dy;
}

// The map's four corners projected to the screen: their bounding box (view pixels); false when one is not visible
// to the projection (or the view is not ready).
bool Session::mapScreenBox3d(float& minx, float& maxx, float& miny, float& maxy) const {
    if (!view3d() || !view3d()->ready() || !data_) return false;
    const float mw = data_->scenario.width * 32.0f, mh = data_->scenario.height * 32.0f;
    minx = miny = 1e9f;
    maxx = maxy = -1e9f;
    for (int i = 0; i < 4; ++i) {
        float sx = 0, sy = 0;
        if (!view3d()->worldToScreen((i & 1) ? mw : 0.0f, (i & 2) ? mh : 0.0f, 0, sx, sy)) return false;
        minx = std::min(minx, sx), maxx = std::max(maxx, sx), miny = std::min(miny, sy), maxy = std::max(maxy, sy);
    }
    return true;
}

// The 3D view centre's allowed range per world axis (see update()): the view's half extent turned with the yaw
// stays inside the map (+ the surround margin); a map smaller than the view is centred (lo == hi).
void Session::camera3dCentreRange(render::PanRange& rx, render::PanRange& ry) const {
    const float c = std::cos(camYaw_), sn = std::sin(camYaw_), hw = viewW_ / (2 * cam_.zoom), hh = viewH_ / (2 * cam_.zoom);
    const float ex = hw * c * c + hh * sn * sn, ey = hh * c * c + hw * sn * sn;
    const float mapW = data_->scenario.width * 32.0f, mapH = data_->scenario.height * 32.0f;
    float m = surroundWanted() ? kSurroundScroll : 0.0f;
    if (const char* e = std::getenv("D2K_CAM_MARGIN")) m = std::atof(e) * 32.0f;  // (check: scroll further past the edge, for clips)
    // Zoomed out so that the whole map is on screen (judged by the projected corners, perspective included): with the
    // Sandstorm look the map may be moved anywhere on screen, all of it staying in view (update() holds it there, in
    // screen space, so the move along a screen edge keeps its speed). The Black look keeps it centred.
    const bool freeFar = settings_.sandstormShroud() && !std::getenv("D2K_SANDSTORM_OFF");
    float bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
    const bool fits = freeFar && mapScreenBox3d(bx0, bx1, by0, by1) && bx1 - bx0 <= viewW_ && by1 - by0 <= viewH_;
    auto axis = [&](float map, float e) {
        if (fits) return render::PanRange{-1e7f, 1e7f};
        if (e * 2 < map + 2 * m) return render::PanRange{e - m, map - e + m};
        return render::PanRange{map / 2, map / 2};
    };
    rx = axis(mapW, ex);
    ry = axis(mapH, ey);
}

bool Session::unitInScreenBox(const game::Unit& u, float x0, float y0, float x1, float y1) const {
    float sx = 0, sy = 0;
    if (!view3d() || !view3d()->worldToScreen(float(game::fixToPixel(u.posX)), float(game::fixToPixel(u.posY)),
                                      float(game::fixToPixel(u.posZ) & 0xff), sx, sy))
        return false;
    return std::min(x0, x1) < sx && sx < std::max(x0, x1) && std::min(y0, y1) < sy && sy < std::max(y0, y1);
}

// Enhanced: the art pack ("original" = unfiltered original pixels, "upscaled" = the built-in
// Scale2x/4x, else artpacks/<name>, falling back to "upscaled" frames) and the Modern effects.
// Original graphics: neither (pixel-exact).
void Session::syncVisuals() {
    const bool enhanced = appliedGraphics_ != Settings::Graphics::Original;
    mapRenderer_->setModernEffects(enhanced && settings_.effects == Settings::Effects::Modern);
    mapRenderer_->softShroud = enhanced && settings_.shroud == Settings::Shroud::Soft;
    mapRenderer_->sandstormShroud = enhanced && settings_.shroudLook == Settings::ShroudLook::Sandstorm;
    mapRenderer_->stormLightning = settings_.stormLightning;
    if (settings_.sandstormShroud()) render::hazeNoisePrewarm();  // (its noise bakes on a worker thread meanwhile)
    mapRenderer_->healthBars = static_cast<int>(settings_.healthBars);
    std::string want = enhanced ? (settings_.artPack.empty() ? std::string("upscaled") : settings_.artPack) : "";
    // Graphics: 3D: the objects' art is the 3D art pack's redesigned frames (whatever the 2D "Art" row says;
    // App only enters 3D with one installed), so a type without a model never shows an original sprite.
    if (appliedGraphics_ == Settings::Graphics::ThreeD) {
        if (!threeDPackKnown_ || threeDPackFor_ != settings_.modelPack) {  // (a directory scan: not every frame)
            threeDPackKnown_ = true;
            threeDPackFor_ = settings_.modelPack;
            threeDPackName_ = render::ArtPack::threeDPack(settings_.modelPack);
        }
        if (!threeDPackName_.empty()) want = threeDPackName_;
    }
    if (skin_) syncUiArt();
    if (want != appliedArtPack_) {
        appliedArtPack_ = want;
        sprites_->setArtPack(nullptr);
        artPack_.reset();
        if (enhanced) {  // (Original: syncGraphics built the Original textures)
            if (want != "original" && want != "upscaled") artPack_ = render::ArtPack::open(want);
            // A community mission's own art never takes the pack's frames / tiles (render/mod_art.hpp).
            if (artPack_ && data_->modArt.active) artPack_->setModArt(&data_->modArt);
            const bool hq = want != "original";
            sprites_->setHq(hq);
            sprites_->setArtPack(artPack_.get());
            mapRenderer_->resetEffects();
            SDL_Log("Art: %s", want.c_str());
        }
        packAnchors_.load(artPack_.get(), data_->templates);
    }
    syncTerrain();
}

// The terrain's look, independent of the unit / building art and the effects. Enhanced (2D):
// Settings::terrain2d - Original = the original tiles (unfiltered), Upscaled = the built-in
// upscale or the chosen art pack's tiles, Designed = the designed terrain baked from above
// (render3d/terrain_bake.*; the upscaled atlas stays for its colour lock and as the fallback),
// Designed (faithful) = the same bake laid out after the original tiles.
// 3D keeps its tiles following the art setting (its own "3D terrain" row picks the style).
// Original graphics: the original tiles (syncGraphics).
void Session::syncTerrain() {
    const bool enhanced = appliedGraphics_ != Settings::Graphics::Original;
    const bool flat = appliedGraphics_ == Settings::Graphics::Enhanced;
    bool hq = enhanced;
    const render::ArtPack* pack = artPack_.get();
    if (flat) {
        hq = settings_.terrain2d != Settings::Terrain2D::Original;
        if (!hq) pack = nullptr;
    } else if (enhanced) {  // 3D: the tiles follow the "Art" row (the objects' 3D art pack has no say)
        hq = settings_.artPack != "original";
        if (!hq || settings_.artPack != appliedArtPack_) pack = nullptr;
    }
    const std::string key = !enhanced ? std::string("classic") : std::string(hq ? "hq|" : "orig|") + (pack ? appliedArtPack_ : "");
    if (key != appliedTerrainKey_) {
        appliedTerrainKey_ = key;
        if (enhanced) {
            const std::string tileset = std::filesystem::path(data_->tilesetName).stem().string();
            atlas_ = std::make_unique<render::TileAtlas>(r_, data_->tiles, hq, pack, tileset);
            mapRenderer_->setAtlas(*atlas_);
            if (r3d_) r3d_->setAtlas(*atlas_);
        }
    }
    const bool designed = flat && settings_.terrain2dBaked();
    if (!designed) {
        mapRenderer_->terrainLayer = nullptr;
        baker_.reset();
        return;
    }
    if (!baker_ && !bakerFailed_) {
        baker_ = render3d::TerrainBaker::create(r_);
        if (!baker_) bakerFailed_ = true;  // logged; the upscaled tiles stay
    }
    if (baker_)
        baker_->setStyle(settings_.terrain2d == Settings::Terrain2D::Faithful ? render3d::TerrainStyle::Faithful
                                                                               : render3d::TerrainStyle::Designed);
}

// Enhanced production icons: the chosen art pack, or - with the built-in "upscaled" art - the
// first installed pack with DATA frames, so the unit / building icons use AI-upscaled pictures
// whenever a pack exists. "original" keeps the HQ upscale of the original icons. (The UI chrome
// itself is procedural, UiSkin.)
void Session::syncUiArt() {
    std::string want;
    if (appliedGraphics_ != Settings::Graphics::Original && settings_.artPack != "original")
        want = settings_.artPack.empty() || settings_.artPack == "upscaled" ? std::string("*") : settings_.artPack;
    if (want == appliedUiPack_) return;
    appliedUiPack_ = want;
    iconSprites_->setArtPack(nullptr);
    uiArtPack_.reset();
    if (want == "*") {
        for (const auto& name : render::ArtPack::available()) {
            auto p = render::ArtPack::open(name);
            if (p && p->frameCount() > 0) {
                uiArtPack_ = std::move(p);
                break;
            }
        }
    } else if (!want.empty()) {
        uiArtPack_ = render::ArtPack::open(want);
    }
    if (uiArtPack_ && data_->modArt.active) uiArtPack_->setModArt(&data_->modArt);  // (campaign icons stay theirs)
    iconSprites_->setArtPack(uiArtPack_.get());
    if (uiArtPack_) SDL_Log("Icon art: %s", uiArtPack_->title().c_str());
}

// ---- Classic view (Settings::classicView; docs/enhanced-graphics.md "Classic view") ----

void Session::classicPeekPress(bool down) {
    if (!classicPeekAvailable()) {
        peekHeld_ = false;
        return;
    }
    if (settings_.classicView == Settings::ClassicView::Toggle) {
        if (down) peekToggled_ = !peekToggled_;
        peekHeld_ = false;
    } else {
        peekHeld_ = down;
    }
}

bool Session::classicPeek() const {
    if (!classicPeekAvailable()) return false;
    if (cfg_.classicPeek) return true;
    return settings_.classicView == Settings::ClassicView::Toggle ? peekToggled_ : peekHeld_;
}

// The original-graphics battlefield resources, made once per session (Enhanced / 3D with the key
// enabled: at the start, so the first press is instant) and kept: the original tile atlas (the
// only sizeable part, tiles x 34 x 34 RGBA texels + its 32 x 32 RGBA CPU copy) and a 1x sprite
// cache whose (small) textures are built on the first frame that shows each sprite.
void Session::ensureClassicPeek() {
    if (peekMap_) return;
    const Uint64 t0 = SDL_GetTicksNS();
    const GameData& g = *data_;
    peekAtlas_ = std::make_unique<render::TileAtlas>(r_, g.tiles, false);
    peekSprites_ = std::make_unique<render::SpriteCache>(r_, g.sprites, g.colours);
    peekMap_ = std::make_unique<render::MapRenderer>(r_, *peekAtlas_, *peekSprites_, g.templates);
    // As in Graphics: Original (Session(), syncGraphics): the original selection overlay,
    // whole-pixel unit positions, no Modern effects, the original shroud edge pieces.
    peekMap_->classicSelection = true;
    peekMap_->softShroud = false;
    peekMap_->healthBars = 0;
    const int n = peekAtlas_->tileCount();
    const double mb = n * (double(render::TileAtlas::kStride) * render::TileAtlas::kStride + 32.0 * 32.0) * 4 / (1024.0 * 1024.0);
    double all = 0;  // every DATA.R16 frame once at 1x RGBA (the sprite cache's lazy upper bound, per house)
    for (const auto& f : g.sprites.frames) all += double(f.width) * f.height * 4;
    SDL_Log("Classic view: original tiles ready (%d tiles, ~%.1f MB texture + CPU copy) in %.1f ms; 1x sprites lazy "
            "(all frames once: %.1f MB)", n, mb, double(SDL_GetTicksNS() - t0) / 1e6, all / (1024.0 * 1024.0));
}

// The classic view: the battlefield drawn like Graphics: Original - one world pixel per texel at a
// whole-pixel camera into peekTarget_ - then scaled onto the Enhanced view at its zoom (whole
// factors nearest, others pixel-art filtering) and shifted by the camera's sub-pixel part, so it
// lines up with the Enhanced overlays (placement, rally flag, selection box) and the input mapping.
void Session::drawClassicPeek(const game::World& world, const game::Scenario& s, int viewW, int viewH) {
    ensureClassicPeek();
    const float z = std::max(0.05f, cam_.zoom);
    const float fx = std::floor(cam_.x), fy = std::floor(cam_.y);
    const int tw = int(std::ceil(viewW / z)) + 2, th = int(std::ceil(viewH / z)) + 2;
    float cw = 0, ch = 0;
    if (peekTarget_) SDL_GetTextureSize(peekTarget_, &cw, &ch);
    if (!peekTarget_ || int(cw) != tw || int(ch) != th) {
        if (peekTarget_) SDL_DestroyTexture(peekTarget_);
        peekTarget_ = SDL_CreateTexture(r_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, tw, th);
        if (!peekTarget_) return;
        SDL_SetTextureBlendMode(peekTarget_, SDL_BLENDMODE_NONE);
    }
    peekMap_->repairHealthBars = mapRenderer_->repairHealthBars;
    peekMap_->allHealthBarsHeld = mapRenderer_->allHealthBarsHeld;
    peekMap_->playerSide = playerSide_;
    peekMap_->showShroud = mapRenderer_->showShroud;
    peekMap_->showMarkers = mapRenderer_->showMarkers;
    SDL_Texture* prev = SDL_GetRenderTarget(r_);
    SDL_Rect vp{}, clip{};
    const bool vpSet = SDL_RenderViewportSet(r_);
    if (vpSet) SDL_GetRenderViewport(r_, &vp);
    const bool clipOn = SDL_RenderClipEnabled(r_);
    if (clipOn) SDL_GetRenderClipRect(r_, &clip);
    SDL_SetRenderTarget(r_, peekTarget_);
    SDL_SetRenderViewport(r_, nullptr);
    SDL_SetRenderClipRect(r_, nullptr);
    SDL_SetRenderDrawColor(r_, 0, 0, 0, 255);
    SDL_RenderClear(r_);
    peekMap_->orderFeedback = &orderFeedback_;
    peekMap_->draw(world, s, render::Camera{fx, fy, 1.0f}, tw, th);
    SDL_SetRenderTarget(r_, prev);
    SDL_SetRenderViewport(r_, vpSet ? &vp : nullptr);
    SDL_SetRenderClipRect(r_, clipOn ? &clip : nullptr);
    SDL_SetTextureScaleMode(peekTarget_, z < 1.0f ? SDL_SCALEMODE_LINEAR
                                         : std::abs(z - std::round(z)) < 1e-3f ? SDL_SCALEMODE_NEAREST
                                                                               : SDL_SCALEMODE_PIXELART);
    // The original's screen shake (gScreenShakeOffset: the frame shifted by -2..2 pixels).
    const float shake = float(world.screenShakeOffset());
    const SDL_FRect dst{(fx - cam_.x) * z, (fy - cam_.y + shake) * z, tw * z, th * z};
    SDL_RenderTexture(r_, peekTarget_, nullptr, &dst);
}

// "Original 1998 graphics": a small caption at the top centre of the battlefield while the
// classic view is on.
void Session::drawClassicPeekLabel() {
    const std::string t = render::tr("Original 1998 graphics");
    const float ts = skin_->ts();
    const float w = skin_->textW(t, ts), h = skin_->textH(ts);
    const float padX = skin_->px(6), padY = skin_->px(2);
    const float x = std::round(viewW_ / 2.0f - w / 2), y = std::round(command_->topBarH() + skin_->px(6));
    skin_->fill(SDL_FRect{x - padX, y - padY, w + 2 * padX, h + 2 * padY}, render::Colour{0, 0, 0, 150});
    skin_->label(t, x, y, render::Colour{240, 225, 190, 255}, ts);
}

// Tactical pause: a bold "PAUSED" in a dark plate with the house accent, centred on cx with its top at
// y, and a smaller hint below (the key only when the last input was not touch). scale = UI text scale.
void Session::drawTacticalPauseMark(float cx, float y, float scale) {
    const Uint64 nowMs = SDL_GetTicks();
    const float inT = (tacticalToggleMs_ > 0 && nowMs >= tacticalToggleMs_)
                          ? std::clamp(float(nowMs - tacticalToggleMs_) / 180.0f, 0.0f, 1.0f)
                          : 1.0f;
    const float ease = 1.0f - (1.0f - inT) * (1.0f - inT);
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.004f);
    // Smoothly fading amber edge vignette around the battlefield in Enhanced / 3D.
    if (!classicUi() && viewW_ > 0 && viewH_ > 0) {
        const float band = skin_->px(18.0f);
        for (int i = 0; i < 4; ++i) {
            const float step = band / 4.0f;
            const Uint8 a = Uint8(std::clamp(int((42.0f + 16.0f * pulse) * ease * float(4 - i) / 4.0f), 0, 75));
            const render::Colour c{235, 165, 62, a};
            const float off = float(i) * step;
            skin_->fill({0, off, float(viewW_), step}, c);
            skin_->fill({0, float(viewH_) - off - step, float(viewW_), step}, c);
            skin_->fill({off, band, step, std::max(0.0f, float(viewH_) - 2 * band)}, c);
            skin_->fill({float(viewW_) - off - step, band, step, std::max(0.0f, float(viewH_) - 2 * band)}, c);
        }
    }
    const std::string t = render::tr("PAUSED");
    const std::string hint = render::tr(touchInput_ ? "Orders run when the game resumes" : "Orders run when the game resumes (Space)");
    const float big = scale * 2.0f, small = scale;
    const float w = skin_->textW(t, big, true), h = skin_->textH(big);
    const float hw = skin_->textW(hint, small), hh = skin_->textH(small);
    const float padX = std::round(h * 0.6f), padY = std::round(h * 0.25f), gap = std::round(hh * 0.3f);
    const float boxW = std::max(w, hw) + 2 * padX, boxH = h + gap + hh + 2 * padY;
    const float slideY = (1.0f - ease) * skin_->px(8.0f);
    const SDL_FRect box{std::round(cx - boxW / 2), std::round(y - slideY), std::round(boxW), std::round(boxH)};
    skin_->fill(box, render::Colour{0, 0, 0, Uint8(std::clamp(int(165.0f * ease), 0, 165))});
    const render::Colour a = skin_->accent();
    skin_->outline(box, render::Colour{a.r, a.g, a.b, Uint8(std::clamp(int((175.0f + 75.0f * pulse) * ease), 0, 250))},
                   std::max(1.0f, std::round(scale)));
    skin_->label(t, std::round(cx - w / 2), box.y + padY,
                 render::Colour{255, 236, 200, Uint8(std::clamp(int(255.0f * ease), 0, 255))}, big, true);
    skin_->label(hint, std::round(cx - hw / 2), box.y + padY + h + gap,
                 render::Colour{220, 205, 175, Uint8(std::clamp(int(255.0f * ease), 0, 255))}, small);
}

// PlayUnitResponse 0x49f240: the selected unit with the highest voice priority speaks
// voices[(order ? 9 : 0) + house*3 + gameTicks%3] (house clamped to the three playable; Emperor: unitVoice),
// queued on the speech channel only while nothing else waits (QueueAudioToPlay(id, 0, 0, 0)).
void Session::unitResponse(bool order) {
    const GameData& g = *data_;
    const auto& me = world_->sides()[playerSide_];
    int best = -1;
    std::uint32_t prio = 0;
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) {
        const auto& u = me.units[i];
        if (!u.selected) continue;
        const std::uint32_t p = g.templates.bin.units[u.type].voicePriority;
        if (prio <= p) { prio = p; best = u.type; }
    }
    if (best >= 0) unitVoice(best, order);
}

// Not original (docs/emperor-campaign.md G7): Emperor (house 3) units don't take the clamped house's (Ordos) voices.
// The Sardaukar keeps its own replies from the player's data (its house-0 column); every other Emperor unit answers
// with OpenD2K's replies over the radio (campaigns/emperor/voice[/ru], same variant pick): infantry (incl. engineers)
// the trooper lines E_ISELn / E_ICONFn, vehicles and aircraft the crew lines E_VSELn / E_VCONFn. Without those
// files, they fall back to the Sardaukar's replies (the first unit type with the Sardaukar behaviour).
void Session::unitVoice(int type, bool order) {
    const auto& me = world_->sides()[playerSide_];
    const auto& bin = data_->templates.bin;
    int house = std::min(2, std::max(0, int(me.house)));
    const int variant = int(world_->gameTicks() % 3);
    if (me.house == 3) {
        house = 0;
        if (bin.units[type].specialBehavior != game::behaviour::kSardaukar) {
            const char* set = bin.units[type].isInfantry ? (order ? "ICONF" : "ISEL") : (order ? "VCONF" : "VSEL");
            const int id = sounds_ ? sounds_->idOf(std::string(SoundBank::kEmperorPrefix) + set + char('1' + variant)) : -1;
            if (id >= 0) return queueSpeech(id, false);
            for (int t = 0; t < int(bin.unitCount) && t < formats::kMaxUnitTypes; ++t)
                if (bin.units[t].specialBehavior == game::behaviour::kSardaukar) {
                    type = t;
                    break;
                }
        }
    }
    queueSpeech(int(bin.units[type].voices[(order ? 9 : 0) + house * 3 + variant]), false);
}

// ---------------------------------------------------------------------------------------
// Sound (re/notes/audio.md)

int Session::sfxVolume() const { return int(std::lround(std::clamp(settings_.soundVolume, 0.0f, 1.0f) * 100)); }

// The battlefield view in map pixels (BattleFieldPosX/Y, BattleFieldWidth/Height).
game::SoundView Session::soundView() const {
    return {int(cam_.x), int(cam_.y), int(viewW_ / cam_.zoom), int(viewH_ / cam_.zoom)};
}

void Session::queueSpeech(int sample, bool queue, int throttle, int priority) {
    if (!out_->ok() || sample < 0) return;
    requestSpeech(sample, queue, throttle, priority, world_->gameTicks());
}

// QueueAudioToPlay with the optional D2K_SPEECH_LOG=1 trace: every request, its flags and what became of it.
void Session::requestSpeech(int sample, bool queue, int throttle, int priority, std::uint32_t ticks) {
    static const bool log = [] {
        const char* e = std::getenv("D2K_SPEECH_LOG");
        return e && *e && *e != '0';
    }();
    snd_.setModern(settings_.modernAnnouncer);
    const auto r = snd_.queueEx(*out_, sample, queue, throttle, priority, ticks);
    if (log)
        SDL_Log("speech: tick %u %s always=%d throttle=%d prio=%d -> %s (waiting %d+%d)", ticks, out_->bank()->nameOf(sample).c_str(),
                int(queue), throttle, priority, game::SoundSystem::resultName(r), snd_.queued(0), snd_.queued(1));
}

void Session::mentatSpeech(const char* name, bool queue) {
    if (!sounds_) return;
    const char* prefix = mentatPrefix();
    if (!prefix) return;
    queueSpeech(sounds_->idOf(std::string(prefix) + name), queue);
}

// PlayMentatSound's house prefix (game::mentatPrefixForHouse): S_ / H_ / O_; the Emperor takes the Harkonnen advisor and
// the Mercenaries the Ordos one (not original).
const char* Session::mentatPrefix() const {
    // The Emperor's announcer: the Harkonnen advisor from the player's own game data for now (owner 2026-11-27: the
    // generated announcer E_<event> sounded off). The E_ files stay on disk and the unit replies keep using them.
    return game::mentatPrefixForHouse(world_->sides()[playerSide_].house);
}

void Session::uiSound(const char* name) {
    if (out_->ok()) game::SoundSystem::playUi(*out_, sounds_->idOf(name), sfxVolume());
}

// Sample id of a world sound event (GetSoundTableID of its name; "%s%d" for numbered ones;
// PlayMentatSound's house prefix).
int Session::sampleOf(const game::SoundEvent& ev) const {
    if (!ev.name) return ev.id;
    if (!sounds_) return -1;
    if (ev.house) {
        const char* prefix = mentatPrefix();
        return prefix ? sounds_->idOf(std::string(prefix) + ev.name) : -1;
    }
    if (ev.variant != 0) return sounds_->idOf(std::string(ev.name) + std::to_string(ev.variant));
    return sounds_->idOf(ev.name);
}

void Session::playSoundEvents(const game::World& world) {
    const game::SoundView view = soundView();
    // Battlefield cues that do not depend on radar power (captures and visible worm strikes).
    const Uint64 evNow = SDL_GetTicks();
    for (const auto& event : world.soundEvents()) {
        if (event.side != playerSide_ || !event.house || !event.name) continue;
        const std::string_view name(event.name);
        if (name == "CAPTURE" && event.spotX >= 0) {
            if (buildingBanners_.size() >= 8) buildingBanners_.erase(buildingBanners_.begin());
            buildingBanners_.push_back({float(event.spotX), float(event.spotY), render::tr("CAPTURED"), false, evNow});
        } else if ((name == "WORMSIGN" || name == "WORMATTACK") && event.spotX >= 0) {
            const bool dup = std::any_of(wormSeismics_.begin(), wormSeismics_.end(), [&](const WormSeismic& s) {
                return s.side == playerSide_ && evNow >= s.sinceMs && evNow - s.sinceMs < 600 &&
                       std::abs(s.wx - float(event.spotX)) < 64.0f && std::abs(s.wy - float(event.spotY)) < 64.0f;
            });
            if (!dup) {
                if (wormSeismics_.size() >= 6) wormSeismics_.erase(wormSeismics_.begin());
                wormSeismics_.push_back({float(event.spotX), float(event.spotY), playerSide_, evNow});
            }
        }
    }
    if (!radarOn()) radarAlarm_ = {};
    else for (const auto& event : world.soundEvents()) {
        if (event.side == playerSide_ && event.house && event.spotX >= 0) {
            if (event.onScreen && !view.contains(event.spotX, event.spotY)) continue;
            const std::string_view name(event.name);
            if (render::AlertLog::Kind k; render::AlertLog::kindOf(name, k)) alertLog_.add(k, event.spotX, event.spotY, evNow);
            if (name == "UNDERATTACK")
                radarAlarm_ = {event.spotX, event.spotY, evNow, render::RadarAlarm::Kind::Attack};
            else if (name == "WORMSIGN")
                radarAlarm_ = {event.spotX, event.spotY, evNow, render::RadarAlarm::Kind::Worm};
        }
    }
    if (!out_->ok()) return;
    const int sfx = sfxVolume();
    for (const auto& ev : world.soundEvents()) {
        if (ev.side >= 0 && ev.side != world.viewSide()) continue;  // another player's speech / sounds
        const int id = sampleOf(ev);
        if (id < 0) continue;
        if (ev.onScreen && !view.contains(ev.spotX, ev.spotY)) continue;
        if (ev.tileX >= 0) {
            if (ev.unique && game::SoundSystem::playing(*out_, id)) continue;
            game::SoundSystem::playAt(*out_, id, ev.tileX, ev.tileY, view, world.width(), sfx);
        } else {
            requestSpeech(id, ev.queue, ev.throttle, ev.priority, world.gameTicks());
        }
    }
}

// Drop-in build-up (render/building_dropin.hpp): the landing thud - the original's concrete placement
// sound (S_BUILDCONC) at the building, one per frame, only for landings in view (Effects reports those).
void Session::playDropInSounds(const game::World& world, const render::Effects& fx) {
    if (fx.dropInImpacts().empty() || !out_->ok() || !sounds_) return;
    static const int kThud = sounds_->idOf("S_BUILDCONC");
    if (kThud < 0) return;
    const auto& im = fx.dropInImpacts().front();
    game::SoundSystem::playAt(*out_, kThud, int(im.x0 + im.x1) / 64, int(im.y0 + im.y1) / 64, soundView(), world.width(),
                              sfxVolume());
}

// Top-left tile of the placement footprint, centred on the cursor. Concrete keeps the
// original anchor (Display__DrawConcretePlacementMarkers 0x4288d0: the cursor cell is the
// top-left of the 4x4 tilesOccupiedSolid mask).
std::pair<int, int> Session::placementTile(float sx, float sy) const {
    float wx = 0, wy = 0;
    screenToWorld(sx, sy, wx, wy, false);
    const auto& t = data_->templates.bin.buildings[std::max(0, placingType_)];
    if (t.specialBehavior == game::building_behaviour::kConcrete) return {int(wx) / 32, int(wy) / 32};
    const int fw = std::max(1, t.artWidth / 32), fh = std::max(1, t.artHeight / 32);
    return {int(wx) / 32 - (fw - 1) / 2, int(wy) / 32 - (fh - 1) / 2};
}

// Picking / box selection with the units where they are drawn (Session::pickDrawn), for one call.
struct Session::DrawnScope {
    const Session& s;
    bool on;
    explicit DrawnScope(const Session& ss) : s(ss), on(ss.pickDrawn() && ss.world_) {
        if (on) s.motion_.applyDrawn(*s.world_);
    }
    ~DrawnScope() {
        if (on) s.motion_.restoreDrawn(*s.world_);
    }
};

void Session::selectInRect(float x0, float y0, float x1, float y1, bool additive) {
    const DrawnScope drawn(*this);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const bool click = (x1 - x0) < 4 && (y1 - y0) < 4;
    if (view3d() && !click) {  // 3D: the box is a screen rectangle, not a world one
        if (!additive) deselectAll();
        auto& me3 = world_->sides()[playerSide_];
        bool other = false;  // (boxSkipsHarvester: anything else in the box leaves the harvesters out)
        for (int i = me3.firstUnit; i != -1 && !other; i = me3.nextObject(i))
            other = me3.units[i].alive && unitInScreenBox(me3.units[i], x0, y0, x1, y1) && !boxSkipsHarvester(me3.units[i]);
        for (int i = me3.firstUnit; i != -1; i = me3.nextObject(i))
            if (me3.units[i].alive && unitInScreenBox(me3.units[i], x0, y0, x1, y1) && !(other && boxSkipsHarvester(me3.units[i])))
                me3.units[i].selected = true;
        return;
    }
    if (view3d()) {  // 3D click: the picked world point as a tiny box
        float px = 0, py = 0;
        screenToWorld((x0 + x1) / 2, (y0 + y1) / 2, px, py);
        x0 = x1 = (px - cam_.x) * cam_.zoom;
        y0 = y1 = (py - cam_.y) * cam_.zoom;
    } else if (click && infantryScaleDrawn() > 1.0f) {  // 2D, infantry drawn bigger: a click on one picks it
        float px = cam_.x + (x0 + x1) / 2 / cam_.zoom, py = cam_.y + (y0 + y1) / 2 / cam_.zoom;
        snapToDrawnInfantry(px, py);
        x0 = x1 = (px - cam_.x) * cam_.zoom;
        y0 = y1 = (py - cam_.y) * cam_.zoom;
    }
    float wx0 = cam_.x + x0 / cam_.zoom, wy0 = cam_.y + y0 / cam_.zoom;
    float wx1 = cam_.x + x1 / cam_.zoom, wy1 = cam_.y + y1 / cam_.zoom;
    if (click) { wx0 -= 12; wy0 -= 12; wx1 += 12; wy1 += 12; }
    auto& me = world_->sides()[playerSide_];
    auto& units = me.units;
    if (!additive) deselectAll();
    bool any = false;
    auto inside = [&](const game::Unit& u) {
        const float px = float(game::fixToPixel(u.posX)), py = float(game::fixToPixel(u.posY));
        return u.alive && px >= wx0 && px <= wx1 && py >= wy0 && py <= wy1;
    };
    bool other = false;  // a box (not a click) with anything but harvesters leaves them out (boxSkipsHarvester)
    if (!click)
        for (const auto& u : units)
            if (inside(u) && !boxSkipsHarvester(u)) { other = true; break; }
    for (auto& u : units) {
        if (!u.alive || (other && boxSkipsHarvester(u))) continue;
        if (inside(u)) {
            u.selected = true;
            any = true;
            if (click) break;
        }
    }
    if (click && !any) {
        // Clicked no unit: select an own building on that tile (GetBuildingOnTile_0).
        int bs = -1, bi = -1;
        const float cx = cam_.x + (x0 + x1) / 2 / cam_.zoom, cy = cam_.y + (y0 + y1) / 2 / cam_.zoom;
        int us = -1, ui = -1;
        if (world_->buildingAt(int(cx) / 32, int(cy) / 32, bs, bi) && bs == playerSide_) {
            me.buildings[bi].selected = true;
        } else if (!additive) {
            // Another side's unit or building: select it for viewing only (as in the original).
            const game::Unit* u = world_->unitAt(int(cx), int(cy), us, ui);
            // (a cloaked enemy is not there for us: as the original click, 0x4433a0)
            if (u && (u->flags & game::unit_flags::kCloaked) && world_->diplomacy(playerSide_, us) != 0) u = nullptr;
            if (u && !(u->flags & game::unit_flags::kExcluded)) world_->sides()[us].units[ui].selected = true;
            else if (bs >= 0) world_->sides()[bs].buildings[bi].selected = true;
        }
    }
}

// DeselectAllForAllSides: other sides' objects can be selected for viewing too.
void Session::deselectAll() {
    for (auto& sd : world_->sides()) {
        for (auto& u : sd.units) u.selected = false;
        for (auto& b : sd.buildings) b.selected = false;
    }
}

bool Session::anyUnitSelected() const {
    const auto& me = world_->sides()[playerSide_];
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
        if (me.units[i].selected) return true;
    return false;
}

// Not original (Modern controls): a drag box leaves harvesters out when it holds anything else, so
// sweeping an army past the spice field does not pick up the economy. A box of harvesters only
// still selects them (as do a click, a double click and E).
bool Session::boxSkipsHarvester(const game::Unit& u) const {
    return !originalControls() && data_->templates.bin.units[u.type].specialBehavior == game::behaviour::kHarvester;
}

// SelectAllUnitsInArea 0x4a5ae0: own units whose pixel position lies strictly inside the box
// (not carried/flying 0x140, not still leaving a factory, not state 0x11). Only when there is
// at least one does it replace the selection. Shift adds instead (not original). `drag`: a mouse
// box (boxSkipsHarvester), not the E key.
bool Session::originalBoxSelect(float x0, float y0, float x1, float y1, bool additive, bool drag) {
    const DrawnScope drawn(*this);
    const int wx0 = int(cam_.x + std::min(x0, x1) / cam_.zoom), wx1 = int(cam_.x + std::max(x0, x1) / cam_.zoom);
    const int wy0 = int(cam_.y + std::min(y0, y1) / cam_.zoom), wy1 = int(cam_.y + std::max(y0, y1) / cam_.zoom);
    auto& me = world_->sides()[playerSide_];
    auto inBox = [&](const game::Unit& u) {
        if ((u.state == game::UnitState::LeavingBuilding && u.posSteps == 0) || int(u.state) == 0x11) return false;
        if (u.flags & 0x140) return false;
        if (view3d()) return unitInScreenBox(u, x0, y0, x1, y1);
        const int px = game::fixToPixel(u.posX), py = game::fixToPixel(u.posY);
        return wx0 < px && px < wx1 && wy0 < py && py < wy1;
    };
    bool any = false, other = false;
    for (int i = me.firstUnit; i != -1 && !other; i = me.nextObject(i))
        if (inBox(me.units[i])) {
            any = true;
            other = !boxSkipsHarvester(me.units[i]);
        }
    if (!any) return false;
    const bool skipHarvesters = drag && other;
    if (!additive) deselectAll();
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
        if (inBox(me.units[i]) && !(skipHarvesters && boxSkipsHarvester(me.units[i]))) me.units[i].selected = true;
    return true;
}

// D2K_PICK_LOG=1 (debug, with Renderer3D::pick's log): the battlefield order a click gave.
static void logOrder(const char* how, game::SmartOrder r, int wx, int wy) {
    static const bool on = [] {
        const char* e = std::getenv("D2K_PICK_LOG");
        return e && *e && *e != '0';
    }();
    if (!on) return;
    static const char* const kNames[] = {"None",       "Move",     "AttackUnit",       "AttackBuilding",
                                         "AttackTile", "Friendly", "TurretAttackUnit", "TurretAttackBuilding", "Enter"};
    SDL_Log("order (%s): %s at cell (%d,%d)", how, kNames[int(r)], wx >> 5, wy >> 5);
}

// A selected unit the deploy command applies to. An MCV counts even without room: World::orderDeploy then
// refuses it with the original's CANTDEPLOY speech (issue #10: the key/click used to do nothing at all).
static bool deployable(const game::World& world, int side, int unitIndex) {
    const game::Unit* u = world.sides()[side].units[unitIndex].alive ? &world.sides()[side].units[unitIndex] : nullptr;
    if (!u) return false;
    return world.unitTemplate(*u).specialBehavior == game::behaviour::kMcv || world.canDeploy(side, unitIndex);
}

KeyContext Session::keyContext() const {
    return {!originalControls(), view3d() != nullptr, SDL_Scancode(SDL_SCANCODE_J + settings_.alarmKey - 'J'),
            SDL_Scancode(SDL_SCANCODE_F2 + settings_.armyKey - 2)};
}

// The hotkeys' camera helpers. The original places the view in whole pixels (BattleFieldPos); glideViewOn is a cut
// without Smooth camera.
void Session::centreOnSelection() {
    auto& me = world_->sides()[playerSide_];
    double sx = 0, sy = 0;
    int n = 0;
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
        if (me.units[i].selected) {
            sx += game::fixToPixel(me.units[i].posX);
            sy += game::fixToPixel(me.units[i].posY);
            ++n;
        }
    if (n == 0) {  // CenterViewportOnSelectedBuildings 0x4a5cd0: the footprints' centres
        for (int i = me.firstBuilding; i != -1; i = me.nextObject(i))
            if (me.buildings[i].selected) {
                const auto& bt = data_->templates.bin.buildings[me.buildings[i].type];
                sx += me.buildings[i].tileX * 32.0 + bt.artWidth / 2.0;
                sy += me.buildings[i].tileY * 32.0 + bt.artHeight / 2.0;
                ++n;
            }
    }
    if (n > 0) glideViewOn(float(sx / n), float(sy / n));
}

void Session::centreOnBase() {
    auto& me = world_->sides()[playerSide_];
    int bi = me.primaryBuilding[0];  // the primary construction yard
    if (bi < 0 || bi >= int(me.buildings.size()) || me.buildings[bi].type < 0 || !me.buildings[bi].alive) {
        bi = -1;
        for (int i = me.firstBuilding; i != -1; i = me.nextObject(i)) { bi = i; break; }
    }
    if (bi >= 0) {
        const auto& b = me.buildings[bi];
        const auto& bt = data_->templates.bin.buildings[b.type];
        glideViewOn(b.tileX * 32.0f + bt.artWidth / 2.0f, b.tileY * 32.0f + bt.artHeight / 2.0f);
        return;
    }
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i))  // no building: the MCV (selected too, as the original)
        if (world_->unitTemplate(me.units[i]).specialBehavior == game::behaviour::kMcv) {
            deselectAll();
            me.units[i].selected = true;
            glideViewOn(float(game::fixToPixel(me.units[i].posX)), float(game::fixToPixel(me.units[i].posY)));
            return;
        }
}

void Session::selectNextUnit() {
    auto& me = world_->sides()[playerSide_];
    auto eligible = [&](const game::Unit& u) {  // not leaving a building / dead / hidden (0x140)
        return u.state != game::UnitState::LeavingBuilding && u.state != game::UnitState::Dead && !(u.flags & 0x140);
    };
    int cur = -1;  // the first selected unit in list order
    for (int i = me.firstUnit; i != -1 && cur < 0; i = me.nextObject(i))
        if (me.units[i].selected && eligible(me.units[i])) cur = i;
    deselectAll();
    int pick = -1;
    if (cur >= 0)
        for (int i = me.nextObject(cur); i != -1 && pick < 0; i = me.nextObject(i))
            if (eligible(me.units[i])) pick = i;
    for (int i = me.firstUnit; i != -1 && pick < 0; i = me.nextObject(i))  // wrap round to the first one
        if (eligible(me.units[i])) pick = i;
    if (pick < 0) return;
    me.units[pick].selected = true;
    centreOnSelection();
}

// B / Shift+B (not original): cycle through the side's production buildings (construction yard, the
// factories of any unit the side could ever build there, starport) in object-list order, starting
// after the selected one, select it and glide the camera to it. Selection is per viewer, no order.
void Session::selectNextFactory(int dir) {
    auto& me = world_->sides()[playerSide_];
    const auto& T = data_->templates.bin;
    auto factory = [&](const game::Building& b) {
        if (!b.alive || b.type < 0 || b.state == 17) return false;  // (17: being sold / gone)
        const auto& bt = T.buildings[b.type];
        if (bt.specialBehavior == game::building_behaviour::kConstructionYard ||
            bt.specialBehavior == game::building_behaviour::kStarport)
            return true;
        for (int t = 0; t < int(T.unitCount); ++t) {
            const auto& ut = T.units[t];
            if (ut.prereq1BuildingGroup == int(bt.buildingGroup) && (ut.prereq1OwnerHouse & bt.ownerHouse)) return true;
        }
        return false;
    };
    std::vector<int> list;
    for (int i = me.firstBuilding; i != -1; i = me.nextObject(i))
        if (factory(me.buildings[std::size_t(i)])) list.push_back(i);
    if (list.empty()) return;
    int cur = -1;  // the selected factory's place in the list
    for (int k = 0; k < int(list.size()) && cur < 0; ++k)
        if (me.buildings[std::size_t(list[std::size_t(k)])].selected) cur = k;
    const int n = int(list.size());
    const int next = cur < 0 ? (dir > 0 ? 0 : n - 1) : ((cur + (dir > 0 ? 1 : -1)) % n + n) % n;
    deselectAll();
    auto& b = me.buildings[std::size_t(list[std::size_t(next)])];
    b.selected = true;
    const auto& bt = T.buildings[b.type];
    glideViewOn(b.tileX * 32.0f + bt.artWidth / 2.0f, b.tileY * 32.0f + bt.artHeight / 2.0f);
}

// One hotkey action (the table: keybindings.cpp). The same effects as the command buttons / clicks, no speech beyond
// what 0x445e90 plays (guard / retreat).
bool Session::doHotkey(KeyAction a) {
    game::World& world = *world_;
    const int side = playerSide_;
    const bool ended = myEndState() != game::GameEnd::None;
    auto& me = world.sides()[side];
    switch (a) {
    case KeyAction::Stop:  // GenerateStopOrder 0x459c40 (max 64)
        for (int i : world.orderGroup(side)) world.orderStop(side, i);
        return true;
    case KeyAction::Deploy:
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
            if (me.units[i].selected && deployable(world, side, i)) world.orderDeploy(side, i);
        return true;
    case KeyAction::Scatter:
        if (!ended && world.orderScatterSelected(side) && !mapRenderer_->classicSelection) {
            const auto& me = world.sides()[std::size_t(side)];
            double sx = 0, sy = 0;
            int n = 0;
            for (int i : world.orderGroup(side)) {
                const auto& u = me.units[std::size_t(i)];
                if (!u.alive || u.state == game::UnitState::Dead) continue;
                sx += double(game::fixToPixel(u.posX));
                sy += double(game::fixToPixel(u.posY));
                ++n;
            }
            if (n > 0) orderFeedback_.addScatter(float(sx / n), float(sy / n));
        }
        return true;
    case KeyAction::Guard:
        if (!ended && world.orderGuardSelected(side)) mentatSpeech("GUARDING", false);
        return true;
    case KeyAction::Retreat:
        if (!ended && world.orderRetreatSelected(side)) mentatSpeech("RETREAT", false);
        return true;
    case KeyAction::Repair:  // 0x445e90: cursor mode 2 (the button toggles; the key sets it)
        if (!ended) cursorMode_ = 2, placingType_ = -1;
        return true;
    case KeyAction::Sell:
        if (!ended) cursorMode_ = 3, placingType_ = -1;
        return true;
    case KeyAction::Upgrades:
        if (!ended && (!world.upgradableBuildings(side).empty() || world.upgradeQueue(side).active)) {
            if (classicUi()) classic_->showUpgradePage();
            else sidebar_->showUpgrades(true);
        }
        return true;
    case KeyAction::Starport:
        if (!ended && world.starportOpen(side)) {
            if (classicUi()) classic_->showStarportPage();
            else sidebar_->showStarport(true);
        }
        return true;
    case KeyAction::SetPrimary:
        if (!ended) world.orderSetPrimarySelected(side);
        return true;
    case KeyAction::SelectArmy: {
        bool found = false;
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) {
            auto& u = me.units[i];
            if (!u.alive || u.state == game::UnitState::Dead || (u.flags & game::unit_flags::kExcluded) ||
                (u.state == game::UnitState::LeavingBuilding && u.posSteps == 0)) continue;
            const auto& t = world.unitTemplate(u);
            if (t.specialBehavior == game::behaviour::kHarvester || t.specialBehavior == game::behaviour::kMcv ||
                t.specialBehavior == game::behaviour::kEngineer || t.specialBehavior == game::behaviour::kSandworm) continue;
            if (t.primaryWeapon < 0 && t.secondaryWeapon < 0 && t.specialBehavior != game::behaviour::kSaboteur) continue;
            if (!found) deselectAll();
            found = true;
            u.selected = true;
        }
        if (found) unitResponse(false);
        return true;
    }
    case KeyAction::LastAlarm:
        if (radarOn() && radarAlarm_.x >= 0) glideViewOn(float(radarAlarm_.x), float(radarAlarm_.y));
        return true;
    case KeyAction::CentreBase: centreOnBase(); return true;
    case KeyAction::NextUnit:
        if (!ended) selectNextUnit();
        return true;
    case KeyAction::NextFactory:
    case KeyAction::PrevFactory:
        if (!ended) selectNextFactory(a == KeyAction::NextFactory ? 1 : -1);
        return true;
    case KeyAction::SelectAllOnScreen:  // SelectAllUnitsInArea over the visible map
        if (!ended && originalBoxSelect(0, 0, viewW_, viewH_, false)) unitResponse(false);
        return true;
    case KeyAction::CentreSelection: centreOnSelection(); return true;
    case KeyAction::PauseMenu:
        if (!ended) setPaused(true);
        return true;
    case KeyAction::ResetCamera:  // 3D: north up, default tilt
        if (view3d()) {
            camYaw_ = std::round(camYaw_ / (2 * render3d::kPi)) * 2 * render3d::kPi;
            camTilt_ = render3d::Camera3D::kDefaultTilt;
        }
        return true;
    default: return false;
    }
}

// Left click on the battlefield in the original scheme (HandleBattlefieldClick 0x4433a0, mode 0,
// left button released; re/notes/timing.md §Input). Ctrl = force attack, Shift = toggle an own
// unit in the selection.
void Session::originalLeftClick(float sx, float sy) {
    game::World& world = *world_;
    const int side = playerSide_;
    auto& me = world.sides()[side];
    float fx = 0, fy = 0;
    screenToWorld(sx, sy, fx, fy);
    const int wx = int(fx), wy = int(fy);
    const int tx = wx >> 5, ty = wy >> 5;
    if (tx < 0 || ty < 0 || tx >= data_->scenario.width || ty >= data_->scenario.height) return;
    const SDL_Keymod mod = SDL_GetModState();
    const bool ctrl = (mod & SDL_KMOD_CTRL) != 0, shift = (mod & SDL_KMOD_SHIFT) != 0;
    const bool alt = (mod & SDL_KMOD_ALT) != 0;  // force move (crushers onto infantry)
    const bool anySel = anyUnitSelected();
    // World::smartOrder = the order part of 0x4433a0 (units, or a selected own turret when no
    // units are selected). Unit orders play the unit response; turret orders are silent.
    auto order = [&] {
        const game::SmartOrder r = world.smartOrder(side, wx, wy, ctrl, alt, shift);
        logOrder("left click", r, wx, wy);
        if (r == game::SmartOrder::Move || r == game::SmartOrder::AttackUnit || r == game::SmartOrder::AttackBuilding ||
            r == game::SmartOrder::AttackTile)
            unitResponse(true);
        return r;
    };
    // Shrouded cell: move there (GenerateUnitMoveOrder) if anything is selected.
    if (world.outsideSight(tx, ty) || (mapRenderer_->showShroud && (world.shroudOf(world.viewSide(), tx, ty) & 0xF) == 1)) {
        if (anySel) {
            for (int i : world.orderGroup(side)) world.orderMove(side, i, tx, ty, shift);  // max 64 (Order limit)
            unitResponse(true);
            orderFeedback(Feedback::Move, fx, fy);  // + AddCursorPuffAnimationToQueue
        }
        return;
    }
    int us = -1, ui = -1;
    if (const game::Unit* u = world.unitAt(wx, wy, us, ui); u && !(u->flags & game::unit_flags::kExcluded)) {
        if (us == side && !ctrl) {
            game::Unit& own = me.units[ui];
            // Not original (owner 2026-11-26): Alt + click on own infantry with units selected moves them onto that
            // cell, so a soldier joins a group of 1..4 (the original's click only selects there and ignores Alt -
            // re/notes/movement.md §4.3; the move itself is the original's: CanUnitUseSquare lets own infantry join
            // while a sub-cell is free). Modern controls get the same from the right click (SmartOrder::Friendly).
            if (alt && !shift && anySel && !own.selected && world.unitTemplate(own).isInfantry) {
                for (int i : world.orderGroup(side)) world.orderMove(side, i, tx, ty);  // max 64 (Order limit)
                unitResponse(true);
                orderFeedback(Feedback::Move, fx, fy);
                return;
            }
            if (shift) {  // SelectUnit(.., toggle)
                own.selected = !own.selected;
            } else if (own.selected && deployable(world, side, ui)) {  // second click on a selected deployer (MCV, Devastator, thumper, saboteur)
                world.orderDeploy(side, ui);  // an MCV with no room says CANTDEPLOY (cursor 13 in the original)
                return;
            } else {  // SelectUnit(.., 0): deselect everything, select this one
                deselectAll();
                own.selected = true;
            }
            unitResponse(false);
            return;
        }
        // Another side's unit (or Ctrl): allied without Ctrl -> select it; with own units selected
        // attack it (Alt + enemy infantry + a crusher: drive over it); with none, a selected own
        // turret in reach fires at it, else select it for viewing only (0x4433a0).
        const game::SmartOrder r = order();
        if (r == game::SmartOrder::AttackUnit || r == game::SmartOrder::TurretAttackUnit)
            orderFeedback(Feedback::AttackUnit, fx, fy, us, ui);  // SetUnitToFlicker
        const bool hidden = (u->flags & game::unit_flags::kCloaked) && world.diplomacy(side, us) != 0;
        if (r == game::SmartOrder::Friendly || (r == game::SmartOrder::None && !anySel && !hidden)) {
            deselectAll();
            world.sides()[us].units[ui].selected = true;
        }
        return;
    }
    int bs = -1, bi = -1;
    if (const game::Building* b = world.buildingAt(tx, ty, bs, bi)) {
        const auto& bt = data_->templates.bin.buildings[b->type];
        if (bs == side && !ctrl) {
            // Refinery + only harvesters: dock; repair pad + a vehicle: repair (0x4433a0 -> 0x459540 / 0x4595e0).
            if (world.orderEnterBuilding(side, bi)) {
                unitResponse(true);
                return;
            }
            if (bt.flags & game::building_flags::kSelectable) {
                // A second click on a selected production building makes it primary.
                if (b->selected) {
                    if (world.orderPrimaryClick(side, tx, ty)) mentatSpeech("PRIMARY", false);
                }
                else if (!(b->flags & (game::building_flags::kBuildup | game::building_flags::kSelling))) {
                    deselectAll();
                    me.buildings[bi].selected = true;
                }
            }
            return;
        }
        // Another side's building (or Ctrl): allied without Ctrl -> select it; a selected own turret
        // fires at it when in range (checked before the units), else units attack it; when nothing
        // is ordered and no units (or a turret) are selected, select it (template flag 0x200).
        const game::SmartOrder r = order();
        if (r == game::SmartOrder::AttackBuilding || r == game::SmartOrder::TurretAttackBuilding)
            orderFeedback(Feedback::AttackBuilding, fx, fy, bs, bi);  // SetBuildingToFlicker
        const bool selectIt = r == game::SmartOrder::Friendly ||
                              (r == game::SmartOrder::None && (!anySel || world.selectedBarrelBuilding(side)));
        if (selectIt && (bt.flags & game::building_flags::kSelectable) &&
            !(b->flags & (game::building_flags::kBuildup | game::building_flags::kSelling))) {
            deselectAll();
            world.sides()[bs].buildings[bi].selected = true;
        }
        return;
    }
    // Open ground: move (Ctrl: attack the ground), both with a cursor puff at the click point.
    const game::SmartOrder r = order();
    if (r == game::SmartOrder::Move) orderFeedback(Feedback::Move, fx, fy);
    else if (r == game::SmartOrder::AttackTile) orderFeedback(Feedback::AttackGround, fx, fy);
}

// Order feedback (render only, render/order_feedback.hpp). Graphics: Original reproduces the
// original: a cursor puff for a move / attack-ground order on the battlefield (0x4433a0 ->
// AddCursorPuffAnimationToQueue 0x456d50; not for radar orders), the attacked target's blink is
// its flicker counter (set by the World orders). Enhanced / 3D: modern ground rings.
void Session::orderFeedback(Feedback kind, float wx, float wy, int targetSide, int targetIndex) {
    const bool original = mapRenderer_->classicSelection;
    switch (kind) {
    case Feedback::Move:
    case Feedback::AttackGround:
        if (original) orderFeedback_.addPuff(int(wx), int(wy));
        else {
            orderFeedback_.addMove(wx, wy, kind == Feedback::AttackGround);
            if (world_) orderFeedback_.addOrderLines(*world_, playerSide_, wx, wy, kind == Feedback::AttackGround, false);
        }
        break;
    case Feedback::RadarMove:
        if (!original) {
            orderFeedback_.addMove(wx, wy, false);
            if (world_) orderFeedback_.addOrderLines(*world_, playerSide_, wx, wy, false, false);
        }
        break;
    case Feedback::AttackMove:  // not original: the puff like a move (Original), an orange ring (Enhanced / 3D)
        if (original) orderFeedback_.addPuff(int(wx), int(wy));
        else {
            orderFeedback_.addAttackMove(wx, wy);
            if (world_) orderFeedback_.addOrderLines(*world_, playerSide_, wx, wy, false, true);
        }
        break;
    case Feedback::RadarAttackMove:
        if (!original) {
            orderFeedback_.addAttackMove(wx, wy);
            if (world_) orderFeedback_.addOrderLines(*world_, playerSide_, wx, wy, false, true);
        }
        break;
    case Feedback::Patrol:
        if (original) orderFeedback_.addPuff(int(wx), int(wy));
        else if (world_ && !orderFeedback_.addPatrol(*world_, playerSide_, wx, wy)) {
            orderFeedback_.addMove(wx, wy, false);
            orderFeedback_.addOrderLines(*world_, playerSide_, wx, wy, false, false);
        }
        break;
    case Feedback::RadarPatrol:
        if (!original && world_ && !orderFeedback_.addPatrol(*world_, playerSide_, wx, wy)) {
            orderFeedback_.addMove(wx, wy, false);
            orderFeedback_.addOrderLines(*world_, playerSide_, wx, wy, false, false);
        }
        break;
    case Feedback::AttackUnit:
    case Feedback::AttackBuilding:
        // Only the target's blink (its flicker counter, as in the original; Enhanced draws it as a brief
        // brightening) - no red ring around it (owner 2026-11-14: "I don't like this red circle").
        break;
    }
}

// Attack-move input (not original; Settings::attackMove, game/attack_move.cpp).
bool Session::attackMoveHeld() const {
    int n = 0;
    const bool* keys = SDL_GetKeyboardState(&n);
    // The physical A key (scancode), so it works with any keyboard layout (a Russian layout has no "a"
    // keycode - the owner's attack-move did nothing there). Same for the other letter hotkeys.
    const SDL_Scancode sc = actionScancode(KeyAction::AttackMove, keyContext());
    if (!keys || sc <= SDL_SCANCODE_UNKNOWN || int(sc) >= n || !keys[sc]) return false;
    return (SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT)) == 0;
}

bool Session::attackMoveActive() const {
    return ruleAttackMove() && !touchInput_ && cursorMode_ == 0 && placingType_ < 0 &&
           (attackMoveArmed_ || attackMoveHeld());
}

bool Session::attackMoveClick(float wx, float wy) {
    const bool patrol = patrolArmed_ && rulePatrol();
    attackMoveArmed_ = patrolArmed_ = false;
    game::World& world = *world_;
    const int side = playerSide_;
    const int tx = int(wx) >> 5, ty = int(wy) >> 5;
    if (!world.inBounds(tx, ty) || !anyUnitSelected()) return false;
    // A visible enemy under the cursor: the ordinary attack order on it (not for a patrol: its far end).
    if (!patrol && !(world.outsideSight(tx, ty) || (mapRenderer_->showShroud && (world.shroudOf(world.viewSide(), tx, ty) & 0xF) == 1))) {
        int os = -1, oi = -1;
        bool enemy = false;
        if (const game::Unit* u = world.unitAt(int(wx), int(wy), os, oi))
            enemy = os != side && world.diplomacy(side, os) != 0 && !(u->flags & game::unit_flags::kExcluded) &&
                    !(u->flags & game::unit_flags::kCloaked);
        if (!enemy && world.buildingAt(tx, ty, os, oi)) enemy = os != side && world.diplomacy(side, os) != 0;
        if (enemy) {
            const game::SmartOrder r = world.smartOrder(side, int(wx), int(wy), false, false);
            logOrder("attack-move click", r, int(wx), int(wy));
            if (r == game::SmartOrder::AttackUnit || r == game::SmartOrder::TurretAttackUnit)
                orderFeedback(Feedback::AttackUnit, wx, wy, os, oi);
            else if (r == game::SmartOrder::AttackBuilding || r == game::SmartOrder::TurretAttackBuilding)
                orderFeedback(Feedback::AttackBuilding, wx, wy, os, oi);
            if (r == game::SmartOrder::AttackUnit || r == game::SmartOrder::AttackBuilding) unitResponse(true);
            if (r != game::SmartOrder::None) return true;
        }
    }
    // Patrol (not original): the selected units attack-move there and back for ever.
    if ((patrol ? world.orderGroupPatrol(side, tx, ty) : world.orderGroupAttackMove(side, tx, ty)) == 0) return false;  // (Order limit)
    orderFeedback(patrol ? Feedback::Patrol : Feedback::AttackMove, wx, wy);
    unitResponse(true);
    return true;
}

// An order through the radar / minimap at world point (wx, wy). Plain: GenerateUnitMoveOrder to
// the cell for every selected unit (0x4433a0 radar branch: outpost with power, units selected; the
// orderGroup keeps the original 64-unit Order limit) + the order response. Smart (Modern controls'
// right click): the same as a right click on that cell of the battlefield - attack what is there
// (Ctrl: force attack, Alt: force move), else move; a shrouded cell is always a plain move.
bool Session::minimapOrder(float wx, float wy, bool smart) {
    game::World& world = *world_;
    const int side = playerSide_;
    if (!anyUnitSelected()) return false;
    const int tx = int(wx) >> 5, ty = int(wy) >> 5;
    if (!world.inBounds(tx, ty)) return false;
    const float cx = tx * 32.0f + 16, cy = ty * 32.0f + 16;
    if (attackMoveActive()) {  // not original: attack-move (or patrol) there
        const bool patrol = patrolArmed_ && rulePatrol();
        attackMoveArmed_ = patrolArmed_ = false;
        if ((patrol ? world.orderGroupPatrol(side, tx, ty) : world.orderGroupAttackMove(side, tx, ty)) == 0) return false;
        unitResponse(true);
        orderFeedback(patrol ? Feedback::RadarPatrol : Feedback::RadarAttackMove, cx, cy);
        return true;
    }
    const SDL_Keymod mod = SDL_GetModState();
    const bool append = (mod & SDL_KMOD_SHIFT) != 0;
    if (smart && !(world.outsideSight(tx, ty) || (mapRenderer_->showShroud && (world.shroudOf(world.viewSide(), tx, ty) & 0xF) == 1))) {
        game::SmartOrder r =
            world.smartOrder(side, int(cx), int(cy), (mod & SDL_KMOD_CTRL) != 0, (mod & SDL_KMOD_ALT) != 0, append);
        if (r == game::SmartOrder::Friendly) {
            for (int i : world.orderGroup(side)) world.orderMove(side, i, tx, ty, append);
            r = game::SmartOrder::Move;
        }
        int ts = -1, ti = -1;
        switch (r) {
        case game::SmartOrder::Move: orderFeedback(Feedback::RadarMove, cx, cy); break;
        case game::SmartOrder::AttackTile: if (!mapRenderer_->classicSelection) orderFeedback_.addMove(cx, cy, true); break;
        case game::SmartOrder::AttackUnit:
            if (world.unitAt(int(cx), int(cy), ts, ti)) orderFeedback(Feedback::AttackUnit, cx, cy, ts, ti);
            break;
        case game::SmartOrder::AttackBuilding:
            if (world.buildingAt(tx, ty, ts, ti)) orderFeedback(Feedback::AttackBuilding, cx, cy, ts, ti);
            break;
        default: return false;
        }
        unitResponse(true);
        return true;
    }
    for (int i : world.orderGroup(side)) world.orderMove(side, i, tx, ty, append);  // GenerateUnitMoveOrder (max 64)
    unitResponse(true);
    orderFeedback(Feedback::RadarMove, cx, cy);
    return true;
}

bool Session::radarOn() const { return world_->radarActive(playerSide_); }
bool Session::minimapNavigate() const { return settings_.minimapNavigates(); }
bool Session::minimapLive() const { return minimapNavigate() || radarOn(); }

bool Session::minimapPoint(float sx, float sy, float& wx, float& wy) const {
    if (!minimapLive()) return false;  // no radar: the logo takes no clicks (Minimap without radar: Original)
    const SDL_FPoint p{sx, sy};
    if (!SDL_PointInRectFloat(&p, &minimapArea_)) return false;  // (phone: the radar may be hidden)
    return minimap_->screenToWorld(sx, sy, wx, wy);
}

bool Session::centreFromMinimap(float sx, float sy) {
    float wx = 0, wy = 0;
    if (!minimapPoint(sx, sy, wx, wy)) return false;
    glideViewOn(wx, wy);
    return true;
}

void Session::glideViewOn(float wx, float wy) {
    if (!smoothCam() || view3d() || classicUi() || !world_) {  // 3D: render3d::Camera3D eases the jump itself
        camSmooth_.cancelGlide();
        centreViewOn(wx, wy);
        return;
    }
    render::Camera to = cam_;
    to.x = wx - viewW_ / (2 * cam_.zoom);
    to.y = wy - viewH_ / (2 * cam_.zoom);
    clampCamera(to, data_->scenario, viewW_, viewH_, cameraBeyond());
    camSmooth_.cancelZoom();
    // Near (within ~1.5 views): a crisp glide; farther: jump close along the travel vector
    // and finish with a short (~125 ms) directional arrival glide to preserve spatial orientation
    // without smearing across the whole map.
    const float vw = viewW_ / cam_.zoom, vh = viewH_ / cam_.zoom;
    const float dx = to.x - cam_.x, dy = to.y - cam_.y;
    if (std::abs(dx) <= 1.5f * vw && std::abs(dy) <= 1.5f * vh) {
        camSmooth_.glideTo(to.x, to.y, 0.055f);
    } else {
        const float dist = std::hypot(dx, dy);
        const float lead = 0.35f * std::min(vw, vh);
        if (dist > lead && dist > 1.0f) {
            render::Camera leadCam = to;
            leadCam.x = to.x - (dx / dist) * lead;
            leadCam.y = to.y - (dy / dist) * lead;
            clampCamera(leadCam, data_->scenario, viewW_, viewH_, cameraBeyond());
            cam_.x = leadCam.x;
            cam_.y = leadCam.y;
            camSmooth_.glideTo(to.x, to.y, 0.042f);
        } else {
            camSmooth_.cancelGlide();
            camSmooth_.stop();
            cam_.x = to.x;
            cam_.y = to.y;
        }
    }
}

void Session::centreViewOn(float wx, float wy) {
    cam_.x = wx - viewW_ / (2 * cam_.zoom);
    cam_.y = wy - viewH_ / (2 * cam_.zoom);
    const render3d::Renderer3D* v = view3d();
    if (!v || !v->ready()) return;
    // 3D: the camera looks at the centre of the drawn area (drawW_: the whole window under a
    // translucent panel), so the visible centre's ground point sits off the look-at point. That
    // offset depends only on zoom / yaw / tilt (ground plane), so subtract it.
    const render3d::Camera3D& c = v->camera();
    float gx = 0, gy = 0;
    c.groundPoint(viewW_ * 0.5f, viewH_ * 0.5f, gx, gy);
    const float lookX = wx - (gx - c.pose().cx), lookY = wy - (gy - c.pose().cy);
    cam_.x = lookX - drawW_ / (2 * cam_.zoom);
    cam_.y = lookY - viewH_ / (2 * cam_.zoom);
}

bool Session::viewFootprint3D(std::vector<SDL_FPoint>& poly) const {
    poly.clear();
    const render3d::Renderer3D* v = view3d();
    if (!v || !v->ready() || !world_) return false;
    const render3d::Camera3D& c = v->camera();
    // The four screen edges, sampled (a ray clamped at the far plane bends an edge).
    constexpr int kSteps = 8;
    const float w = float(viewW_), h = float(viewH_);
    const SDL_FPoint corner[5] = {{0, 0}, {w, 0}, {w, h}, {0, h}, {0, 0}};
    for (int e = 0; e < 4; ++e)
        for (int i = 0; i < kSteps; ++i) {
            const float t = float(i) / kSteps;
            float gx = 0, gy = 0;
            c.groundPoint(corner[e].x + (corner[e + 1].x - corner[e].x) * t,
                          corner[e].y + (corner[e + 1].y - corner[e].y) * t, gx, gy);
            poly.push_back({gx, gy});
        }
    // Sutherland-Hodgman against the map rectangle.
    const float mapW = world_->width() * 32.0f, mapH = world_->height() * 32.0f;
    auto clip = [&](auto inside, auto cut) {
        std::vector<SDL_FPoint> out;
        for (std::size_t i = 0; i < poly.size(); ++i) {
            const SDL_FPoint a = poly[i], b = poly[(i + 1) % poly.size()];
            const bool ia = inside(a), ib = inside(b);
            if (ia) out.push_back(a);
            if (ia != ib) out.push_back(cut(a, b));
        }
        poly.swap(out);
    };
    auto atX = [](SDL_FPoint a, SDL_FPoint b, float x) {
        const float t = (x - a.x) / (b.x - a.x);
        return SDL_FPoint{x, a.y + (b.y - a.y) * t};
    };
    auto atY = [](SDL_FPoint a, SDL_FPoint b, float y) {
        const float t = (y - a.y) / (b.y - a.y);
        return SDL_FPoint{a.x + (b.x - a.x) * t, y};
    };
    clip([](SDL_FPoint p) { return p.x >= 0; }, [&](SDL_FPoint a, SDL_FPoint b) { return atX(a, b, 0); });
    clip([&](SDL_FPoint p) { return p.x <= mapW; }, [&](SDL_FPoint a, SDL_FPoint b) { return atX(a, b, mapW); });
    clip([](SDL_FPoint p) { return p.y >= 0; }, [&](SDL_FPoint a, SDL_FPoint b) { return atY(a, b, 0); });
    clip([&](SDL_FPoint p) { return p.y <= mapH; }, [&](SDL_FPoint a, SDL_FPoint b) { return atY(a, b, mapH); });
    return true;
}

void Session::layout() {
    scaledOutputSize(r_, outW_, outH_);  // the window (at the fullscreen render scale), also while classicTarget_ is bound
    if (cfg_.outputW > 0 && cfg_.outputH > 0) outW_ = cfg_.outputW, outH_ = cfg_.outputH;  // offscreen (previews)
    // Output pixels per window point (Render resolution: Full on a Retina display; also changes
    // when the window moves to another display). Sizes below are chosen in points and drawn in
    // pixels, so Full looks the same size as Half, only sharper. The map zoom is in pixels.
    if (const float ppp = cfg_.outputW > 0 ? 1.0f : pixelsPerPoint(r_); ppp != ppp_) {
        if (!classicUi()) {  // keep the view centre
            const float oz = cam_.zoom, nz = oz * ppp / ppp_;
            cam_.x += outW_ / (2 * oz) - outW_ / (2 * nz);
            cam_.y += outH_ / (2 * oz) - outH_ / (2 * nz);
            cam_.zoom = nz;
        }
        ppp_ = ppp;
    }
    const int ptW = std::max(1, int(std::lround(outW_ / ppp_))), ptH = std::max(1, int(std::lround(outH_ / ppp_)));
    phone_ = false;
    if (classicUi()) {
        // Original frame at the game resolution (scale 1), scaled to the window: an integer
        // factor when that fills most of it, else the exact fit (letterboxed either way).
        Settings::gameResolution(settings_.resolution, ptW, ptH, gameW_, gameH_);  // the same game size at either density
        const float fit = std::min(float(outW_) / float(gameW_), float(outH_) / float(gameH_));
        float s = fit;
        if (fit >= 1.0f && std::floor(fit) / fit >= 0.85f) s = std::floor(fit);
        // The auto game size is rounded up (Settings::gameResolution): when an integer factor covers the window with
        // less than one game pixel to spare, use it and let the overshoot be cropped (no black bars on 20:9 phones).
        if (const float r = std::round(fit); r >= 1.0f && gameW_ * r >= outW_ && gameW_ * r < outW_ + r &&
                                              gameH_ * r >= outH_ && gameH_ * r < outH_ + r)
            s = r;
        present_ = SDL_FRect{std::floor((outW_ - gameW_ * s) / 2), std::floor((outH_ - gameH_ * s) / 2), gameW_ * s, gameH_ * s};
        classic_->layout(gameW_, gameH_);
        const SDL_Rect bf = classic_->battlefield();
        viewW_ = bf.w;
        viewH_ = bf.h;
        drawW_ = viewW_;
        mapTop_ = bf.y;
        cam_.zoom = 1.0f;
        return;
    }
    mapTop_ = 0;
    phone_ = world_ && phoneWanted(ptW, ptH);
    if (phone_) {
        layoutPhone(ptW, ptH);
        return;
    }
    // Settings::uiScale (Enhanced / 3D): auto = UiSkin::scaleFor, else a fixed percentage; read
    // every frame, so a change in the pause options applies at once.
    skin_->setScale(Settings::uiScaleFor(settings_.uiScale, render::UiSkin::scaleFor(ptW, ptH), ptW) * ppp_);
    viewW_ = std::max(64, outW_ - int(skin_->px(160)));
    viewH_ = outH_;
    // Settings "Panel transparency" (Enhanced, not original): the column is translucent and the
    // battlefield is drawn under it as well (drawW_); viewW_ stays the visible / clickable part
    // (camera limits, edge of the clickable map, view centre).
    const auto pt = settings_.panelTransparency;
    const float opacity = pt == Settings::PanelTransparency::Medium ? 0.4f : pt == Settings::PanelTransparency::Light ? 0.65f : 1.0f;
    skin_->setPanelOpacity(opacity, opacity >= 1.0f ? 1.0f : opacity + 0.05f);
    drawW_ = opacity < 1.0f ? outW_ : viewW_;
    command_->layout(float(viewW_), outW_, outH_);
    minimapArea_ = command_->radarRect();
}

bool Session::overUi(float x, float y) const {
    if (classicUi()) return false;
    if (threatArrowRect_.w > 0 && x >= threatArrowRect_.x && y >= threatArrowRect_.y &&
        x < threatArrowRect_.x + threatArrowRect_.w && y < threatArrowRect_.y + threatArrowRect_.h)
        return true;
    if (!phone_ && !replay_ && idleHarvRect_.w > 0 && x >= idleHarvRect_.x && y >= idleHarvRect_.y &&
        x < idleHarvRect_.x + idleHarvRect_.w && y < idleHarvRect_.y + idleHarvRect_.h)
        return true;
    if (!phone_ && !replay_ && specialPillRect_.w > 0 && x >= specialPillRect_.x && y >= specialPillRect_.y &&
        x < specialPillRect_.x + specialPillRect_.w && y < specialPillRect_.y + specialPillRect_.h)
        return true;
    if (!phone_ && !replay_ && idleArmyRect_.w > 0 && x >= idleArmyRect_.x && y >= idleArmyRect_.y &&
        x < idleArmyRect_.x + idleArmyRect_.w && y < idleArmyRect_.y + idleArmyRect_.h)
        return true;
    if (alertRowAt(x, y) >= 0) return true;
    if (phone_) {
        const SDL_FPoint p{x, y};
        return hud_->contains(x, y) || hud_->inDrawer(x, y) || SDL_PointInRectFloat(&p, &minimapArea_);
    }
    return controlGroupAt(x, y) != 0 || x >= viewW_ || command_->contains(x, y) || sidebar_->contains(x, y);
}

// Control groups (render/control_groups.hpp): single player Unit::groupId as the original; multiplayer this
// player's own table - the UI never changes simulated World state outside the order stream.
int Session::controlGroupAt(float x, float y) const {
    if (classicUi() || phone_ || replay_) return 0;
    const SDL_FPoint point{x, y};
    for (int i = 0; i < int(groupCards_.size()); ++i)
        if (SDL_PointInRectFloat(&point, &groupCards_[i])) return i + 1;
    return 0;
}

void Session::drawControlGroups() {
    groupCards_.fill({});
    if (replay_) return;
    struct Group {
        int type = -1, count = 0, selected = 0;
        std::int64_t hp = 0, hpMax = 0;
    };
    std::array<Group, 10> groups{};
    const auto& owner = world_->sides()[playerSide_];
    const auto& T = world_->rules().templates->bin;
    const Uint64 nowMs = SDL_GetTicks();
    const std::uint32_t simTick = world_->gameTicks();
    const bool resetTrack = groupTrackSide_ != playerSide_ || groupSlotSamples_.size() != owner.units.size();
    const bool updateDamage = resetTrack || simTick != groupTrackTick_;
    if (resetTrack) {
        groupTrackSide_ = playerSide_;
        groupSlotSamples_.assign(owner.units.size(), GroupSlotSample{});
        groupHitMs_.fill(0);
    }
    int selected = 0;
    for (int i = owner.firstUnit; i != -1; i = owner.nextObject(i)) {
        const auto& u = owner.units[i];
        if (!u.alive || u.state == game::UnitState::Dead) continue;
        selected += u.selected;
        const int group = groups_.groupOf(u);
        if (group < 1 || group > 10) continue;
        auto& g = groups[group - 1];
        if (!g.count) g.type = u.type;
        ++g.count;
        g.selected += u.selected;
        g.hp += std::max(0, int(u.health));
        g.hpMax += std::max(1, int(T.units[u.type].hitPoints));
        if (updateDamage) {
            auto& slot = groupSlotSamples_[std::size_t(i)];
            if (!resetTrack && slot.group == group && slot.bornTick == u.bornTick && int(u.health) < slot.health)
                groupHitMs_[group - 1] = nowMs;
            slot = {group, u.bornTick, int(u.health)};
        }
    }
    if (updateDamage && !resetTrack) {
        // Linear O(N) pass for units that died since the previous tracked tick.
        for (std::size_t i = 0; i < groupSlotSamples_.size(); ++i) {
            auto& slot = groupSlotSamples_[i];
            if (slot.group < 1 || slot.group > 10) continue;
            const auto& u = owner.units[i];
            if (!u.alive || u.bornTick != slot.bornTick || u.state == game::UnitState::Dead) {
                groupHitMs_[slot.group - 1] = nowMs;
                slot.group = 0;
            } else if (groups_.groupOf(u) != slot.group) {
                slot.group = 0;
            }
        }
    }
    if (updateDamage) groupTrackTick_ = simTick;
    if (selected)
        for (int i = owner.firstBuilding; i != -1; i = owner.nextObject(i))
            if (owner.buildings[i].selected) { ++selected; break; }

    const float pad = skin_->px(4), width = skin_->px(43), height = skin_->px(26);
    const int columns = std::max(1, int((viewW_ - pad) / (width + pad)));
    int slot = 0;
    for (int i = 0; i < int(groups.size()); ++i) {
        const auto& g = groups[i];
        if (!g.count) {
            groupLastCount_[i] = 0;
            groupLastHp_[i] = 0;
            continue;
        }
        groupLastCount_[i] = g.count;
        groupLastHp_[i] = g.hp;

        auto& rect = groupCards_[i];
        rect = {pad + (slot % columns) * (width + pad), outH_ - (1 + slot / columns) * (height + pad), width, height};
        ++slot;
        // Brief golden scale-pop + sheen when this group is assigned (Ctrl+N) or recalled (N).
        float gpop = 0.0f;
        if (groupFlashGrp_ == i + 1 && groupFlashMs_ > 0 && nowMs >= groupFlashMs_ && nowMs - groupFlashMs_ < 240) {
            gpop = std::sin((float(nowMs - groupFlashMs_) / 240.0f) * 3.14159265f);
        }
        SDL_FRect drawRc = rect;
        if (gpop > 0.0f) {
            const float ex = skin_->px(2.0f) * gpop;
            drawRc = {rect.x - ex, rect.y - ex, rect.w + 2.0f * ex, rect.h + 2.0f * ex};
        }
        const bool active = selected == g.count && g.selected == g.count;
        const auto state = active ? render::UiSkin::Bezel::Lit : render::UiSkin::Bezel::Normal;
        skin_->bezelUnder(drawRc, state);
        const auto inner = skin_->bezelInner(drawRc);
        skin_->sprite(iconSprites_->get(data_->templates.firstUnitIconFrame + g.type, owner.house), inner);
        skin_->bezelOver(drawRc, state);
        // Slim average HP bar along the bottom edge of the group card.
        if (g.hpMax > 0) {
            const float frac = std::clamp(float(double(g.hp) / double(g.hpMax)), 0.0f, 1.0f);
            const float bh = std::max(2.0f, skin_->px(2.0f));
            const SDL_FRect bar{inner.x, inner.y + inner.h - bh, inner.w, bh};
            skin_->fill(bar, render::Colour{0, 0, 0, 185});
            const render::Colour hc = frac > 0.5f ? render::Colour{50, 225, 70, 240}
                                    : frac > 0.25f ? render::Colour{245, 200, 50, 240}
                                                   : render::Colour{240, 55, 40, 240};
            skin_->fill({bar.x, bar.y, std::round(bar.w * frac), bar.h}, hc);
        }
        auto badge = [&](const std::string& text, bool left) {
            const float scale = skin_->ts(), w = skin_->textW(text, scale, true), h = skin_->textH(scale);
            const float x = left ? inner.x : inner.x + inner.w - w, y = left ? inner.y : inner.y + inner.h - h - skin_->px(2.0f);
            skin_->fill({x, y, w, h}, {18, 12, 8, 225});
            skin_->label(text, x, y, left ? render::UiSkin::kGold : render::UiSkin::kSand, scale, true);
        };
        badge(std::to_string((i + 1) % 10), true);
        badge(std::to_string(g.count), false);
        if (active) skin_->outline(drawRc, render::UiSkin::kGold, skin_->px(1.5f));
        if (gpop > 0.0f) {
            skin_->fill(inner, render::Colour{255, 232, 145, Uint8(std::clamp(int(gpop * 80.0f), 0, 80))});
            skin_->outline(drawRc, render::Colour{255, 236, 155, Uint8(std::clamp(int(gpop * 245.0f), 0, 245))},
                           std::max(1.5f, skin_->px(1.8f)));
        }
        if (groupHitMs_[i] > 0 && nowMs >= groupHitMs_[i] && nowMs - groupHitMs_[i] < 2400) {
            const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.015f);
            const float fade = 1.0f - float(nowMs - groupHitMs_[i]) / 2400.0f;
            skin_->fill(inner, render::Colour{255, 48, 36, Uint8(std::clamp(int((28.0f + 42.0f * pulse) * fade), 0, 80))});
            skin_->outline(drawRc, render::Colour{255, 72, 52, Uint8(std::clamp(int((120 + 135 * pulse) * fade), 0, 255))},
                           std::max(1.5f, skin_->px(1.8f)));
        }
    }
}

void Session::controlGroup(int grp, bool assign) {
    groupFlashGrp_ = grp;
    groupFlashMs_ = SDL_GetTicks();
    if (assign) {
        groupLastCount_.fill(0);
        groupLastHp_.fill(0);
        groupTrackSide_ = -1;
        if (grp >= 1 && grp <= 10) groupHitMs_[grp - 1] = 0;
        groups_.assign(*world_, playerSide_, grp);
        return;
    }
    deselectAll();  // also another side's object being viewed
    groups_.select(*world_, playerSide_, grp);
}

// Original UI input (HandleBattlefieldClick 0x4433a0): clicks outside the battlefield go to the
// sidebar / options bar; battlefield events are moved into map coordinates and handled by the
// common code (repair/sell/target modes first).
bool Session::handleClassicEvent(SDL_Event& e) {
    game::World& world = *world_;
    classic_->navigateWithoutRadar = minimapNavigate();  // (the pause menu may have changed it)
    const bool ended = myEndState() != game::GameEnd::None;
    switch (e.type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        const float x = e.button.x, y = e.button.y;
        if (e.button.button == SDL_BUTTON_RIGHT) cursorMode_ = 0;  // right press clears the click mode
        if (!classic_->inBattlefield(x, y)) {
            if (ended) return true;
            if (e.button.button == SDL_BUTTON_RIGHT) placingType_ = -1;
            // Modern controls on the original radar: left = camera (also with units selected), right =
            // order there (minimapOrder smart). Original controls: the original's radar (left with units
            // selected = move there, else centre the view; right = deselect), in ClassicSidebar.
            int rwx = 0, rwy = 0;
            if (!originalControls() && classic_->radarToWorld(x, y, world, playerSide_, rwx, rwy)) {
                // (Minimap without radar: Navigate - radar off: the camera only, no orders.)
                if (e.button.button == SDL_BUTTON_RIGHT) {
                    if (radarOn()) minimapOrder(rwx + 16.0f, rwy + 16.0f, true);
                    return true;
                }
                if (e.button.button == SDL_BUTTON_LEFT && radarOn() && attackMoveActive() && anyUnitSelected()) {
                    minimapOrder(rwx + 16.0f, rwy + 16.0f, false);  // attack-move (not original)
                    return true;
                }
                if (e.button.button == SDL_BUTTON_LEFT) {
                    cam_.x = rwx - viewW_ / (2 * cam_.zoom);
                    cam_.y = rwy - viewH_ / (2 * cam_.zoom);
                    minimapDrag_ = true;
                    return true;
                }
            }
            const auto act = classic_->mouseDown(x, y, e.button.button, world, playerSide_, anyUnitSelected());
            classicAction(act);
            for (const auto& name : classic_->takeSounds())  // QueueAudioToPlay(id, 0, 0, 0)
                if (sounds_) queueSpeech(sounds_->idOf(name), false);
            return true;
        }
        e.button.y -= float(mapTop_);
        if (!ended && e.button.button == SDL_BUTTON_LEFT && cursorMode_ != 0 && placingType_ < 0) {
            classicMapClick(e.button.x, e.button.y);
            return true;
        }
        return false;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP:
        classic_->mouseUp(e.button.button);
        if (e.button.button == SDL_BUTTON_LEFT) minimapDrag_ = false;
        e.button.y -= float(mapTop_);
        return false;
    case SDL_EVENT_MOUSE_MOTION:
        rawMouseX_ = e.motion.x;
        rawMouseY_ = e.motion.y;
        if (minimapDrag_) {
            int wx = 0, wy = 0;
            if (classic_->radarToWorld(e.motion.x, e.motion.y, world, playerSide_, wx, wy)) {
                cam_.x = wx - viewW_ / (2 * cam_.zoom);
                cam_.y = wy - viewH_ / (2 * cam_.zoom);
            }
        }
        e.motion.y -= float(mapTop_);
        return false;
    case SDL_EVENT_MOUSE_WHEEL: {
        const bool trackpad = trackpadWheel(e.wheel);
        if (trackpad && classic_->inBattlefield(e.wheel.mouse_x, e.wheel.mouse_y)) {
            if (dragging_) rightMoved_ = true;  // right button + scroll is a gesture, not a click
            panByScroll(e.wheel);  // (the original view has a fixed scale: no zoom to give the right button)
            return true;
        }
        classic_->wheel(e.wheel.mouse_x, e.wheel.mouse_y, e.wheel.y, world, playerSide_);
        return true;  // the original view has a fixed scale
    }
    default: return false;
    }
}

// Extended queue: left +1, Shift+left +10, right = infinite (again: cancel the type), Ctrl+right
// (or Cmd+right) = one fewer. Special weapons never get here as BuildUnit/CancelUnit orders that
// the extended queue accepts, so they keep the original orders.
void Session::unitIconClick(int type, bool cancel) {
    game::World& world = *world_;
    const int side = playerSide_;
    if (!ruleExtendedQueue()) {
        if (cancel) world.orderCancelUnit(side, type);
        else if (world.orderBuildUnit(side, type)) {
            ++quickCounts_[type];
            saveQuickBuild();
        }
        return;
    }
    const SDL_Keymod mod = SDL_GetModState();
    if (!cancel) {  // the phone layout's quick-build strip puts the most ordered types first
        quickCounts_[type] += (mod & SDL_KMOD_SHIFT) ? 10 : 1;
        saveQuickBuild();
    }
    bool queued = false;
    if (!cancel) queued = world.orderAutoAdd(side, type, (mod & SDL_KMOD_SHIFT) ? 10 : 1);
    else if (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) queued = world.orderAutoRemove(side, type);
    else queued = world.orderAutoInfinite(side, type);
    if (!queued) {  // not a queueable type (special weapons): the original orders
        if (cancel) world.orderCancelUnit(side, type);
        else world.orderBuildUnit(side, type);
    }
}

void Session::classicAction(const render::ClassicAction& a) {
    game::World& world = *world_;
    const int side = playerSide_;
    using A = render::ClassicAction;
    switch (a.kind) {
    case A::BuildBuilding: buildingIconClick(a.type); break;
    case A::CancelBuilding: world.orderCancelBuilding(side, a.type); placingType_ = -1; break;
    case A::BeginPlacement: placingType_ = a.type; planPlacing_ = false; cursorMode_ = 0; break;
    case A::BuildUnit: unitIconClick(a.type, false); break;
    case A::CancelUnit: unitIconClick(a.type, true); break;
    case A::SpecialWeapon: world.orderSpecialWeapon(side, a.type); break;
    case A::TargetWeapon: cursorMode_ = a.type == game::behaviour::kOrnithopter ? 4 : 5; weaponBehaviour_ = a.type; break;
    case A::Upgrade: world.orderUpgrade(side, a.type); break;
    case A::CancelUpgrade: world.orderCancelUpgrade(side, a.type); break;
    case A::RepairMode: cursorMode_ = cursorMode_ == 2 ? 0 : 2; placingType_ = -1; break;
    case A::SellMode: cursorMode_ = cursorMode_ == 3 ? 0 : 3; placingType_ = -1; break;
    // 0x4433a0: the mentat confirms guard / retreat (QueueAudioToPlay flag 0), no unit voice.
    case A::Guard: if (world.orderGuardSelected(side)) mentatSpeech("GUARDING", false); break;
    case A::Retreat: if (world.orderRetreatSelected(side)) mentatSpeech("RETREAT", false); break;
    case A::Options: setPaused(true); break;
    case A::RadarCentre:
        cam_.x = a.x - viewW_ / (2 * cam_.zoom);
        cam_.y = a.y - viewH_ / (2 * cam_.zoom);
        minimapDrag_ = true;
        break;
    case A::RadarMove: minimapOrder(a.x * 32.0f + 16, a.y * 32.0f + 16, false); break;  // GenerateUnitMoveOrder (max 64)
    case A::Deselect: deselectAll(); break;
    case A::StarportPick: world.orderStarportPick(side, a.type); break;
    case A::StarportUnpick: world.orderStarportUnpick(side, a.type); break;
    case A::StarportPurchase: world.orderStarportPurchase(side); break;
    case A::StarportCancel: world.orderStarportCancel(side); break;
    case A::None: break;
    }
}

// Left click on the battlefield in a click mode (0x4433a0 modes 2..5).
void Session::classicMapClick(float mx, float my) {
    game::World& world = *world_;
    const int side = playerSide_;
    float fx = 0, fy = 0;
    screenToWorld(mx, my, fx, fy);
    const int wx = int(fx), wy = int(fy);
    const int tx = wx >> 5, ty = wy >> 5;
    if (!world.inBounds(tx, ty)) return;
    if (cursorMode_ == 4 || cursorMode_ == 5) {
        world.orderSpecialWeapon(side, weaponBehaviour_, tx, ty);
        cursorMode_ = 0;
        return;
    }
    int bs = -1, bi = -1;
    if (world.buildingAt(tx, ty, bs, bi)) {  // (a building on the tile: only it counts, as in 0x4433a0)
        if (bs != side) return;
        if (cursorMode_ == 2) world.orderRepairBuilding(side, bi);
        else world.orderSellBuilding(side, bi);
        return;
    }
    if (cursorMode_ == 2) {  // own damaged vehicle with a repair pad: GenerateRepairSingleUnitOrder (nearest pad / carryall)
        const int type = world.orderRepairModeUnit(side, wx, wy);
        if (type >= 0) unitVoice(type, true);  // that unit's order voice (0x4433a0 repair mode)
    }
}

void Session::handleEvent(const SDL_Event& ev) {
    if (net_ && handleChatEvent(ev)) return;  // network chat (Enter)
    if (replay_ && handleReplayEvent(ev)) return;  // the replay viewer's keys (session_replay.cpp)
    // Network game: Tab (held) shows the players with their ping, the input delay and the pauses left.
    if (net_ && (ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP) && ev.key.key == SDLK_TAB && result_ == SessionResult::None) {
        netBoard_ = ev.type == SDL_EVENT_KEY_DOWN;
        return;
    }
    // Ctrl+Shift+C: the cheats page (also while paused; again closes it). Off with Settings::cheats.
    if (ruleCheats() && ev.type == SDL_EVENT_KEY_DOWN && ev.key.scancode == SDL_SCANCODE_C && !ev.key.repeat && (ev.key.mod & SDL_KMOD_CTRL) &&
        (ev.key.mod & SDL_KMOD_SHIFT) && result_ == SessionResult::None) {
        if (cheatsOpen_) {
            cheatsOpen_ = false;
            if (!cheatsFromPause_) setPaused(false);
        } else if (myEndState() == game::GameEnd::None) {
            openCheats(paused_);
        }
        return;
    }
    // Tab: the classic view (Enhanced / 3D; Settings::classicView Hold / Toggle). Also while paused
    // (the pause menu shows the battlefield behind it). The original binds no action to Tab; its
    // Space opens the in-game menu like Esc (Game__MainLoopFrame 0x448550, KeyIsDown1[VK_SPACE]).
    if ((ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP) && ev.key.key == SDLK_TAB &&
        result_ == SessionResult::None && (classicPeekAvailable() || peekHeld_)) {
        if (ev.type == SDL_EVENT_KEY_UP) classicPeekPress(false);
        else if (!ev.key.repeat) classicPeekPress(true);
        if (!paused_) return;  // paused: the menu's Ui moves its focus with Tab too
    }
    if (net_ && handleNetClick(ev)) return;  // the network overlay's buttons (drop player, resume)
    if (paused_ || result_ != SessionResult::None) return;  // the pause menu handles input via Ui
    // Network pause (Phase C): Space / Pause asks every peer to pause after the same tick, or resumes.
    if (net_ && ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && (ev.key.key == SDLK_SPACE || ev.key.key == SDLK_PAUSE) &&
        !(ev.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT))) {
        netTogglePause();
        return;
    }
    if (netPausedHard() && !(ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_ESCAPE) &&
        (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP || ev.type == SDL_EVENT_KEY_DOWN))
        return;  // paused without the tactical-pause rule: no orders (Esc still opens the menu)
    syncGraphics();
    layout();
    // Tactical pause (not original; Settings::tacticalPause): Space or the Pause key, both mouse
    // schemes. Space is otherwise unbound here (the original's Space opened its in-game menu, which
    // P / Esc do); with the setting off it stays unbound, as before.
    if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && (ev.key.key == SDLK_SPACE || ev.key.key == SDLK_PAUSE) &&
        !(ev.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT)) && (tacticalPaused_ || tacticalPauseAvailable())) {
        toggleTacticalPause();
        return;
    }
    SDL_Event e = ev;
    if (classicUi()) toGameEvent(e);
    if (classicUi() && handleClassicEvent(e)) return;
    game::World& world = *world_;
    const int side = playerSide_;
    const bool ended = myEndState() != game::GameEnd::None;
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
        if (e.key.key == SDLK_ESCAPE && attackMoveArmed_) {  // Esc first drops a pending attack-move
            attackMoveArmed_ = patrolArmed_ = false;
            break;
        }
        if (e.key.scancode >= SDL_SCANCODE_F5 && e.key.scancode <= SDL_SCANCODE_F8 && !e.key.repeat &&
            !(e.key.mod & SDL_KMOD_ALT) && !ended) {
            const int slot = int(e.key.scancode - SDL_SCANCODE_F5);
            const bool save = (e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
            if (save) {
                float wx = cam_.x + float(viewW_) / (2.0f * cam_.zoom);
                float wy = cam_.y + float(viewH_) / (2.0f * cam_.zoom);
                if (view3d()) screenToWorld(float(viewW_) * 0.5f, float(viewH_) * 0.5f, wx, wy, false);
                camBookmarks_[slot] = {true, wx, wy};
                toastText_ = render::trf("Camera %d saved", slot + 1);
                toastSinceMs_ = SDL_GetTicks();
                toastUntilMs_ = toastSinceMs_ + 1400;
            } else if (camBookmarks_[slot].set) {
                glideViewOn(camBookmarks_[slot].wx, camBookmarks_[slot].wy);
            }
            break;
        }
        if (e.key.scancode == SDL_SCANCODE_F9 && !e.key.repeat && mpGame() && !net_) {  // hot-seat: next human side
            cycleViewSide();
            break;
        }
        // Attack-move (not original): A toggles the armed mode in both schemes (A, click, or A again to
        // cancel; the original has no A hotkey); holding A while clicking works too (attackMoveHeld).
        if (e.key.scancode == actionScancode(KeyAction::AttackMove, keyContext()) && !e.key.repeat && ruleAttackMove() &&
            !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT))) {
            if (attackMoveArmed_ && !patrolArmed_) attackMoveArmed_ = patrolArmed_ = false;
            else if (anyUnitSelected() && placingType_ < 0 && cursorMode_ == 0) attackMoveArmed_ = true;
            patrolArmed_ = false;
        }
        // Patrol (not original): W arms it like A (W again, Esc, a right click ... cancel), then a click on the far end.
        if (e.key.scancode == actionScancode(KeyAction::Patrol, keyContext()) && !e.key.repeat && rulePatrol() &&
            !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT))) {
            if (patrolPending()) attackMoveArmed_ = patrolArmed_ = false;
            else if (anyUnitSelected() && placingType_ < 0 && cursorMode_ == 0) attackMoveArmed_ = patrolArmed_ = true;
        }
        if (e.key.key == SDLK_ESCAPE) {
            if (cheatMenu_ && cheatMenu_->placing()) cheatMenu_->cancelPlacing();
            else if (placingType_ >= 0) placingType_ = -1;
            else if (!ended) setPaused(true);
            break;
        }
        // (M debug markers / F shroud view are cheats now: the Cheats page's Toggles - owner 2026-11-15.)
        // The table's keys (keybindings.cpp); not while the cheats page is up.
        if (!cheatsOpen_) {
            const KeyAction ka = resolveKey(e.key.scancode, SDL_GetModState(), keyContext());
            if (ka != KeyAction::None && ka != KeyAction::AttackMove && ka != KeyAction::Patrol && ka != KeyAction::TurnLeft && ka != KeyAction::TurnRight &&
                ka != KeyAction::TiltUp && ka != KeyAction::TiltDown && (!e.key.repeat || ka == KeyAction::Stop) && doHotkey(ka))
                break;
        }
        {
            if (e.key.key >= SDLK_0 && e.key.key <= SDLK_9) {
                // Control groups (UI-side): Ctrl+N assigns, N selects; 0 is group 10.
                const int grp = e.key.key == SDLK_0 ? 10 : int(e.key.key - SDLK_1) + 1;
                const bool assign = (SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
                controlGroup(grp, assign);
                // Smooth camera (not original): the same group key twice within 0.4 s centres the
                // view on the group (a glide when near).
                const Uint64 nowNs = SDL_GetTicksNS();
                if (!assign && !e.key.repeat && grp == lastGroupKey_ && nowNs - lastGroupKeyNs_ < 400000000ull) {
                    centreOnSelection();
                    lastGroupKey_ = -1;
                } else if (!e.key.repeat) {
                    lastGroupKey_ = assign ? -1 : grp;
                    lastGroupKeyNs_ = nowNs;
                }
            }
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (view3d() && e.button.button == SDL_BUTTON_MIDDLE && e.button.x < viewW_) { middleDrag_ = true; break; }
        if (ended) break;  // the end prompt takes clicks
        // World beyond the map: a click on the land out there shows a red cross (the click itself goes on as ever).
        if (!overUi(e.button.x, e.button.y)) markOutside(e.button.x, e.button.y, true);
        if (!classicUi()) {
            const float x = e.button.x, y = e.button.y;
            const int button = e.button.button;
            if (button == SDL_BUTTON_LEFT) {
                if (const int row = alertRowAt(x, y); row >= 0) {
                    const auto& a = alertLog_.e[std::size_t(alertRowRef_[std::size_t(row)])];
                    glideViewOn(float(a.x), float(a.y));
                    break;
                }
            }
            if (button == SDL_BUTTON_LEFT && !phone_ && !replay_ && idleArmyRect_.w > 0 && x >= idleArmyRect_.x &&
                y >= idleArmyRect_.y && x < idleArmyRect_.x + idleArmyRect_.w && y < idleArmyRect_.y + idleArmyRect_.h) {
                auto& me = world.sides()[std::size_t(playerSide_)];
                const auto& T = world.rules().templates->bin;
                int first = -1, next = -1;
                bool seenCursor = false;
                for (int i = me.firstUnit; i >= 0; i = me.nextObject(i)) {
                    const auto& u = me.units[std::size_t(i)];
                    if (!u.alive || u.state != game::UnitState::Idle || (u.flags & game::unit_flags::kExcluded)) continue;
                    const auto& ut = T.units[u.type];
                    if (ut.primaryWeapon < 0 || ut.specialBehavior == game::behaviour::kHarvester ||
                        ut.specialBehavior == game::behaviour::kMcv || ut.specialBehavior == game::behaviour::kCarryall ||
                        ut.specialBehavior == game::behaviour::kEngineer || ut.specialBehavior == game::behaviour::kSaboteur ||
                        ut.specialBehavior == game::behaviour::kFrigate || ut.specialBehavior == game::behaviour::kOrnithopter ||
                        ut.specialBehavior == game::behaviour::kDeathHand)
                        continue;
                    if (first < 0) first = i;
                    if (seenCursor && next < 0) next = i;
                    if (i == idleArmyCursor_) seenCursor = true;
                }
                const int pick = next >= 0 ? next : first;
                if (pick >= 0) {
                    idleArmyCursor_ = pick;
                    deselectAll();
                    me.units[std::size_t(pick)].selected = true;
                    unitLocator_ = {playerSide_, pick, me.units[std::size_t(pick)].bornTick, SDL_GetTicks()};
                    glideViewOn(float(game::fixToPixel(me.units[std::size_t(pick)].posX)),
                                float(game::fixToPixel(me.units[std::size_t(pick)].posY)));
                }
                break;
            }
            if (button == SDL_BUTTON_LEFT && !phone_ && !replay_ && specialPillRect_.w > 0 && x >= specialPillRect_.x &&
                y >= specialPillRect_.y && x < specialPillRect_.x + specialPillRect_.w && y < specialPillRect_.y + specialPillRect_.h) {
                if (specialPillStarport_) {
                    if (sidebar_) sidebar_->showStarport(true);
                } else if (specialPillReady_ && specialPillBeh_ >= 0) {
                    if (specialPillBeh_ == game::behaviour::kOrnithopter || specialPillBeh_ == game::behaviour::kDeathHand) {
                        cursorMode_ = specialPillBeh_ == game::behaviour::kOrnithopter ? 4 : 5;
                        weaponBehaviour_ = specialPillBeh_;
                        placingType_ = -1;
                    } else {
                        world.orderSpecialWeapon(playerSide_, specialPillBeh_);
                    }
                } else if (sidebar_) {
                    sidebar_->showPalace(true);
                }
                break;
            }
            if (button == SDL_BUTTON_LEFT && !phone_ && !replay_ && idleHarvRect_.w > 0 && x >= idleHarvRect_.x && y >= idleHarvRect_.y &&
                x < idleHarvRect_.x + idleHarvRect_.w && y < idleHarvRect_.y + idleHarvRect_.h) {
                auto& me = world.sides()[std::size_t(playerSide_)];
                const auto& T = world.rules().templates->bin;
                int first = -1, next = -1;
                bool seenCursor = false;
                for (int i = me.firstUnit; i >= 0; i = me.nextObject(i)) {
                    const auto& u = me.units[std::size_t(i)];
                    if (!u.alive || u.state != game::UnitState::Idle || (u.flags & game::unit_flags::kExcluded)) continue;
                    if (T.units[u.type].specialBehavior != game::behaviour::kHarvester) continue;
                    if (first < 0) first = i;
                    if (seenCursor && next < 0) next = i;
                    if (i == idleHarvCursor_) seenCursor = true;
                }
                const int pick = next >= 0 ? next : first;
                if (pick >= 0) {
                    idleHarvCursor_ = pick;
                    deselectAll();
                    me.units[std::size_t(pick)].selected = true;
                    unitLocator_ = {playerSide_, pick, me.units[std::size_t(pick)].bornTick, SDL_GetTicks()};
                    glideViewOn(float(game::fixToPixel(me.units[std::size_t(pick)].posX)),
                                float(game::fixToPixel(me.units[std::size_t(pick)].posY)));
                }
                break;
            }
            if (button == SDL_BUTTON_LEFT && threatArrowRect_.w > 0 && x >= threatArrowRect_.x && y >= threatArrowRect_.y &&
                x < threatArrowRect_.x + threatArrowRect_.w && y < threatArrowRect_.y + threatArrowRect_.h) {
                if (radarOn() && radarAlarm_.x >= 0) glideViewOn(float(radarAlarm_.x), float(radarAlarm_.y));
                break;
            }
            const int group = controlGroupAt(x, y);
            const bool focusGroup = button == SDL_BUTTON_LEFT && e.button.clicks == 2 && group == lastGroupCard_;
            lastGroupCard_ = button == SDL_BUTTON_LEFT ? group : 0;
            if (group) {
                if (button == SDL_BUTTON_LEFT) {
                    controlGroup(group, false);
                    if (focusGroup) centreOnSelection();
                }
                break;
            }
            // Every right press clears the repair / sell click mode (0x4433a0).
            if (button == SDL_BUTTON_RIGHT && (cursorMode_ == 2 || cursorMode_ == 3)) {
                cursorMode_ = 0;
                break;
            }
            hudActiveNs_ = SDL_GetTicksNS();
            if (phone_ && phoneMouseDown(x, y, button)) break;
            using C = render::CommandAction;
            const auto ca = phone_ ? render::CommandAction{} : command_->mouseDown(x, y, button, e.button.clicks, world, side);
            switch (ca.kind) {
            case C::CentreUnitType: {
                const auto& owner = world.sides()[side];
                for (int i = owner.firstUnit; i != -1; i = owner.nextObject(i)) {
                    const auto& unit = owner.units[i];
                    if (unit.selected && unit.type == ca.type && unit.state != game::UnitState::Dead) {
                        glideViewOn(float(game::fixToPixel(unit.posX)), float(game::fixToPixel(unit.posY)));
                        break;
                    }
                }
                break;
            }
            case C::FilterUnitType:
                for (auto& owner : world.sides()) {
                    for (int i = owner.firstUnit; i != -1; i = owner.nextObject(i)) {
                        auto& unit = owner.units[i];
                        if (&owner != &world.sides()[side] || unit.type != ca.type) unit.selected = false;
                    }
                    for (int i = owner.firstBuilding; i != -1; i = owner.nextObject(i)) owner.buildings[i].selected = false;
                }
                break;
            case C::Options: setPaused(true); break;
            case C::RepairMode: cursorMode_ = cursorMode_ == 2 ? 0 : 2; placingType_ = -1; break;
            case C::SellMode: cursorMode_ = cursorMode_ == 3 ? 0 : 3; placingType_ = -1; break;
            // 0x4433a0: the mentat confirms guard / retreat (QueueAudioToPlay flag 0), no unit voice.
            case C::Guard: if (world.orderGuardSelected(side)) mentatSpeech("GUARDING", false); break;
            case C::Retreat: if (world.orderRetreatSelected(side)) mentatSpeech("RETREAT", false); break;
            case C::Upgrade: sidebar_->showUpgrades(true); break;
            case C::Starport: sidebar_->showStarport(true); break;
            case C::None: break;
            }
            if (ca.kind != C::None) break;
            // The minimap (Enhanced / 3D; radar active). Original controls = the original radar: left
            // with units selected moves them there, else centres the view (drag keeps centring); right
            // deselects. Modern controls: left = camera (drag), right = order there (minimapOrder).
            // Minimap without radar (Navigate, radar off): left = camera only; no radar orders.
            if (float mwx = 0, mwy = 0; minimapPoint(x, y, mwx, mwy)) {
                if (button == SDL_BUTTON_LEFT) {
                    if (radarOn() && (originalControls() || attackMoveActive()) && anyUnitSelected()) {
                        minimapOrder(mwx, mwy, false);
                    } else {
                        glideViewOn(mwx, mwy);
                        minimapDrag_ = true;
                        minimapJumpMs_ = SDL_GetTicks();
                        minimapJumpWx_ = mwx;
                        minimapJumpWy_ = mwy;
                    }
                } else if (button == SDL_BUTTON_RIGHT) {
                    if (originalControls()) deselectAll();
                    else if (radarOn()) minimapOrder(mwx, mwy, true);
                }
                break;
            }
            if (sidebarLive(x, y)) {
                const auto act = sidebar_->click(x, y, button, world, side);
                if (sidebar_->takeInsufficientFundsFlash() && command_) command_->flashInsufficientFunds();
                if (phone_) phoneSidebarAction(act.kind);
                using A = render::SidebarAction;
                switch (act.kind) {
                case A::BuildBuilding: buildingIconClick(act.type); break;
                case A::CancelBuilding: world.orderCancelBuilding(side, act.type); placingType_ = -1; break;
                case A::BeginPlacement: placingType_ = act.type; planPlacing_ = false; cursorMode_ = 0; break;
                case A::BuildUnit: unitIconClick(act.type, false); break;
                case A::CancelUnit: unitIconClick(act.type, true); break;
                case A::SpecialWeapon: world.orderSpecialWeapon(side, act.type); break;
                case A::TargetWeapon:
                    cursorMode_ = act.type == game::behaviour::kOrnithopter ? 4 : 5;
                    weaponBehaviour_ = act.type;
                    placingType_ = -1;
                    break;
                case A::StarportPick: world.orderStarportPick(side, act.type); break;
                case A::StarportUnpick: world.orderStarportUnpick(side, act.type); break;
                case A::StarportPurchase: world.orderStarportPurchase(side); break;
                case A::StarportCancel: world.orderStarportCancel(side); break;
                case A::Upgrade: world.orderUpgrade(side, act.type); break;
                case A::CancelUpgrade: world.orderCancelUpgrade(side, act.type); break;
                default: break;
                }
                break;
            }
            if (overUi(x, y)) break;  // the panels' frames take the click
            if ((cursorMode_ == 2 || cursorMode_ == 3) && button == SDL_BUTTON_LEFT && placingType_ < 0) {
                classicMapClick(x, y);  // repair / sell a building
                break;
            }
        }
        if ((cursorMode_ == 4 || cursorMode_ == 5) && e.button.x < viewW_) {  // air strike / Death Hand target
            if (e.button.button == SDL_BUTTON_LEFT) classicMapClick(e.button.x, e.button.y);
            else cursorMode_ = 0;
            break;
        }
        if (cheatMenu_ && cheatMenu_->placing() && e.button.x < viewW_) {  // cheat spawn placement
            if (e.button.button == SDL_BUTTON_LEFT && beyondMap(e.button.x, e.button.y)) {
                mentatSpeech("CANTBUILD", true);
            } else if (e.button.button == SDL_BUTTON_LEFT) {
                const bool keep = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                float cwx = 0, cwy = 0;
                screenToWorld(e.button.x, e.button.y, cwx, cwy, false);
                if (!cheatMenu_->click(world, cwx, cwy, keep))
                    mentatSpeech("CANTBUILD", true);
            } else if (e.button.button == SDL_BUTTON_RIGHT) {
                cheatMenu_->cancelPlacing();
            }
            break;
        }
        if (placingType_ >= 0 && e.button.x < viewW_) {
            if (e.button.button == SDL_BUTTON_LEFT && beyondMap(e.button.x, e.button.y)) {
                mentatSpeech("CANTBUILD", true);
            } else if (e.button.button == SDL_BUTTON_LEFT) {
                const auto [px, py] = placementTile(e.button.x, e.button.y);
                std::array<bool, 16> ok{};
                if (wallLineAllowed()) {  // wall lines (not original): the release lays it (finishWallLine)
                    wallDrag_ = true;
                    wallDragX_ = px;
                    wallDragY_ = py;
                } else if (planPlacing_) {  // build plans (not original): where the building in production will go
                    const game::QueueState q = world.buildingQueue(side);
                    if (q.active && q.type == placingType_ && world.canPlaceBuilding(side, placingType_, px, py, &ok) &&
                        world.orderBuildPlan(side, placingType_, px, py, false, false)) {
                        placingType_ = -1;
                        planPlacing_ = false;
                    } else {
                        mentatSpeech("CANTBUILD", true);
                    }
                } else if (world.canPlaceBuilding(side, placingType_, px, py, &ok) && world.orderPlaceBuilding(side, placingType_, px, py)) {
                    const auto& pt = data_->templates.bin.buildings[placingType_];
                    const std::uint32_t rawMask =
                        pt.specialBehavior == game::building_behaviour::kConcrete ? pt.tilesOccupiedSolid : pt.tilesOccupiedAll;
                    std::uint32_t appliedMask = 0;
                    for (int i = 0; i < 16; ++i)
                        if (((rawMask >> i) & 1) && ok[i]) appliedMask |= (1u << i);
                    placementFlash_ = {px, std::max(1, py), appliedMask, SDL_GetTicks()};
                    placingType_ = -1;
                } else
                    mentatSpeech("CANTBUILD", true);  // 0x4433a0 placement mode
            } else if (e.button.button == SDL_BUTTON_RIGHT) {
                placingType_ = -1;
                wallDrag_ = false;
            }
            break;
        }
        if (e.button.button == SDL_BUTTON_RIGHT) {
            dragging_ = true;
            rightMoved_ = false;
            camSmooth_.dragBegin();  // (also stops a glide / coasting view: the hand holds the map)
            camSmooth_.cancelGlide();
            rightPressX_ = e.button.x;
            rightPressY_ = e.button.y;
            // Original controls: a right click on the battlefield deselects (HandleBattlefieldClick 0x4433a0).
            // "Right-drag keeps selection" ON: on the RELEASE, and only when the pointer did not move past the
            // drag threshold (a right-drag pan keeps the selection; issue #7), see MOUSE_BUTTON_UP. OFF: on the
            // press (owner 2026-11-14), the pan still works while the button is held.
            if (originalControls() && !settings_.rightDragKeepsSelection && e.button.x < viewW_ && !ended) deselectAll();
        }
        if (e.button.button == SDL_BUTTON_LEFT) {
            if (!classicUi() && centreFromMinimap(e.button.x, e.button.y)) minimapDrag_ = true;
            else if (e.button.x < viewW_) {
                leftDown_ = true;
                leftX_ = e.button.x;
                leftY_ = e.button.y;
                screenToWorld(leftX_, leftY_, leftWX_, leftWY_, false);  // the box's anchor on the ground
            }
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e.button.button == SDL_BUTTON_MIDDLE) middleDrag_ = false;
        if (e.button.button == SDL_BUTTON_LEFT && wallDrag_) {  // wall lines (not original)
            if (e.button.x >= viewW_ || e.button.y < 0 || e.button.y >= viewH_ || overUi(e.button.x, e.button.y) ||
                beyondMap(e.button.x, e.button.y)) {
                wallDrag_ = false;  // let go off the battlefield: no line, the wall stays ready to place
                break;
            }
            const auto [px, py] = placementTile(e.button.x, e.button.y);
            finishWallLine(px, py);
            break;
        }
        if (!classicUi()) {
            command_->mouseUp();
            sidebar_->mouseUp();
        }
        if (e.button.button == SDL_BUTTON_RIGHT) {
            // Smooth camera: a drag pan let go while moving keeps some of its speed (a flick).
            if (dragging_ && rightMoved_ && smoothCam())
                camSmooth_.dragRelease(double(SDL_GetTicksNS()) / 1e9, 6000.0f / cam_.zoom);
            dragging_ = false;
            if (!rightMoved_ && !controlGroupAt(e.button.x, e.button.y) && e.button.x < viewW_ && !ended && !beyondMap(e.button.x, e.button.y)) {
                if (originalControls()) {
                    // Original: a plain right click (no drag-scroll) deselects (already done on the press if the
                    // "Right-drag keeps selection" setting is off)
                    if (settings_.rightDragKeepsSelection) deselectAll();
                } else {
                    // Modern: smart order for the selected units (or a selected own turret):
                    // attack the enemy unit/building under the cursor, else move there. Ctrl =
                    // force attack (any unit/building, else the tile), Alt = force move (crushers
                    // drive over enemy infantry). Own/allied objects: move onto them. A selected
                    // own factory (no units): set its rally point (platform/rally_ui.hpp).
                    float wx = 0, wy = 0;
                    screenToWorld(e.button.x, e.button.y, wx, wy);
                    const SDL_Keymod mod = SDL_GetModState();
                    const bool attackMove = ruleAttackMove() && attackMoveHeld() && cursorMode_ == 0;
                    attackMoveArmed_ = patrolArmed_ = false;  // a right click drops "A then click"
                    if (attackMove && attackMoveClick(wx, wy)) {
                        // A + right click: attack-move (not original)
                    } else if (settings_.rallyPoints && rallyClick(world, side, int(wx), int(wy))) {
                        uiSound("BUTTON");
                    } else {
                        game::SmartOrder r = world.smartOrder(side, int(wx), int(wy), (mod & SDL_KMOD_CTRL) != 0,
                                                              (mod & SDL_KMOD_ALT) != 0, (mod & SDL_KMOD_SHIFT) != 0);
                        logOrder("right click", r, int(wx), int(wy));
                        if (r == game::SmartOrder::Friendly && anyUnitSelected()) {
                            const int tx = int(wx) >> 5, ty = int(wy) >> 5;
                            for (int i : world.orderGroup(side)) world.orderMove(side, i, tx, ty, (mod & SDL_KMOD_SHIFT) != 0);
                            r = game::SmartOrder::Move;
                        }
                        int ts = -1, ti = -1;
                        if (r == game::SmartOrder::Move) orderFeedback(Feedback::Move, wx, wy);
                        else if (r == game::SmartOrder::AttackTile) orderFeedback(Feedback::AttackGround, wx, wy);
                        else if ((r == game::SmartOrder::AttackUnit || r == game::SmartOrder::TurretAttackUnit) &&
                                 world.unitAt(int(wx), int(wy), ts, ti))
                            orderFeedback(Feedback::AttackUnit, wx, wy, ts, ti);
                        else if ((r == game::SmartOrder::AttackBuilding || r == game::SmartOrder::TurretAttackBuilding) &&
                                 world.buildingAt(int(wx) >> 5, int(wy) >> 5, ts, ti))
                            orderFeedback(Feedback::AttackBuilding, wx, wy, ts, ti);
                        if (r == game::SmartOrder::Move || r == game::SmartOrder::AttackUnit ||
                            r == game::SmartOrder::AttackBuilding || r == game::SmartOrder::AttackTile ||
                            r == game::SmartOrder::Enter)
                            unitResponse(true);
                    }
                }
            }
        }
        if (e.button.button == SDL_BUTTON_LEFT) {
            minimapDrag_ = false;
            const bool plainClick = !(std::abs(e.button.x - leftX_) >= 4 && std::abs(e.button.y - leftY_) >= 4);
            if (leftDown_ && !(plainClick && beyondMap(e.button.x, e.button.y))) {  // (a click beyond the map does nothing)
                if (plainClick && ev.button.clicks == 2 && !attackMoveActive() &&
                    !(SDL_GetModState() & (SDL_KMOD_SHIFT | SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) &&
                    selectVisibleUnitsOfTypeAt(ev.button.x, ev.button.y)) {
                    leftDown_ = false;
                    break;
                }
                refreshBoxAnchor();
                const bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                if (originalControls()) {
                    // A box needs >= 4 px in both directions (0x4433a0), else it is a click.
                    const bool box = std::abs(e.button.x - leftX_) >= 4 && std::abs(e.button.y - leftY_) >= 4;
                    const bool alt = (SDL_GetModState() & SDL_KMOD_ALT) != 0;  // Alt: factory rally point (not original)
                    float rwx = 0, rwy = 0;
                    if (!box && alt) screenToWorld(e.button.x, e.button.y, rwx, rwy, false);
                    float awx = 0, awy = 0;
                    const bool attackMove = !box && attackMoveActive();  // A + left click (not original)
                    if (attackMove) screenToWorld(e.button.x, e.button.y, awx, awy);
                    if (!box && alt && settings_.rallyPoints && rallyClick(world, side, int(rwx), int(rwy)))
                        uiSound("BUTTON");
                    else if (attackMove && attackMoveClick(awx, awy)) {
                    } else if (!box) originalLeftClick(e.button.x, e.button.y);
                    else if (originalBoxSelect(leftX_, leftY_, e.button.x, e.button.y, shift, true)) unitResponse(false);
                } else {
                    // A then left click / A + left click: attack-move (not original); a drag still selects.
                    const bool box = std::abs(e.button.x - leftX_) >= 4 && std::abs(e.button.y - leftY_) >= 4;
                    float awx = 0, awy = 0;
                    const bool attackMove = !box && attackMoveActive();
                    if (attackMove) screenToWorld(e.button.x, e.button.y, awx, awy);
                    attackMoveArmed_ = false;  // (patrolArmed_ stays for attackMoveClick, which consumes it)
                    if (!attackMove) patrolArmed_ = false;
                    float pwx = 0, pwy = 0;
                    // Not original (Modern's click used to only re-select it; issue #4): a click on an already selected
                    // deployer (MCV, Devastator, thumper, saboteur) deploys it, as the original's second click does.
                    bool deployClick = false;
                    if (!box && !shift && !attackMove && !(SDL_GetModState() & SDL_KMOD_CTRL)) {
                        float dwx = 0, dwy = 0;
                        screenToWorld(e.button.x, e.button.y, dwx, dwy);
                        int us = -1, ui = -1;
                        if (const game::Unit* u = world_->unitAt(int(dwx), int(dwy), us, ui);
                            u && us == side && !(u->flags & game::unit_flags::kExcluded) && u->selected &&
                            deployable(*world_, side, ui)) {
                            world_->orderDeploy(side, ui);
                            deployClick = true;
                        }
                    }
                    const bool primaryClick = !deployClick && !box && !shift && !attackMove && !anyUnitSelected();
                    if (primaryClick) screenToWorld(e.button.x, e.button.y, pwx, pwy);
                    // Not original (Modern's click used to re-select the building): a click on an already selected own
                    // production building makes it primary, as the original's click does (0x4433a0).
                    if (deployClick) {
                    } else if (primaryClick && world_->orderPrimaryClick(side, int(pwx) >> 5, int(pwy) >> 5)) {
                        mentatSpeech("PRIMARY", false);
                    } else if (!(attackMove && attackMoveClick(awx, awy))) {
                        selectInRect(leftX_, leftY_, e.button.x, e.button.y, shift);
                        unitResponse(false);
                    }
                }
            }
            leftDown_ = false;
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        mouseX_ = e.motion.x;
        mouseY_ = e.motion.y;
        if (!dragging_ && !minimapDrag_ && !middleDrag_ && !ended && !overUi(e.motion.x, e.motion.y))
            markOutside(e.motion.x, e.motion.y, false);  // the pointer over the land beyond the map
        if (minimapDrag_ && !classicUi()) centreFromMinimap(e.motion.x, e.motion.y);
        if (dragging_) {
            // A right click that wobbles a few px is still a click (deselect / order), not a pan: only a
            // move of more than ~6 points from the press turns it into a drag (owner 2026-11-14: right click
            // often failed to deselect during fast play). Event coordinates are output pixels.
            const float tol = 6.0f * std::max(1.0f, pixelsPerPoint(r_));
            if (std::abs(e.motion.x - rightPressX_) > tol || std::abs(e.motion.y - rightPressY_) > tol) rightMoved_ = true;
            panView(-e.motion.xrel / cam_.zoom, -e.motion.yrel / cam_.zoom);
            if (rightMoved_) camSmooth_.dragSample(-e.motion.xrel / cam_.zoom, -e.motion.yrel / cam_.zoom, double(SDL_GetTicksNS()) / 1e9);
        }
        if (middleDrag_ && view3d()) {  // 3D: middle drag turns (x) and tilts (y) the camera
            camYaw_ += e.motion.xrel * 0.006f;
            camTilt_ = std::clamp(camTilt_ - e.motion.yrel * 0.005f, render3d::Camera3D::kMinTilt, render3d::Camera3D::kMaxTilt);
        }
        break;
    case SDL_EVENT_MOUSE_WHEEL: {
        // Zoom around the mouse cursor (or scroll the sidebar).
        float mx = 0, my = 0;
        SDL_GetMouseState(&mx, &my);  // window points -> output pixels
        const float ppp = windowToPixels(r_);
        mx *= ppp;
        my *= ppp;
        if (sidebarLive(mx, my)) { sidebar_->scroll(mx, my, e.wheel.y); break; }
        // Not original: the wheel over the minimap zooms it (x1 / x2 / x4) on large maps.
        if (!phone_ && minimapLive() && e.wheel.y != 0) {
            const SDL_FPoint p{mx, my};
            if (SDL_PointInRectFloat(&p, &minimapArea_)) {
                minimap_->stepZoom(e.wheel.y > 0 ? 1 : -1);
                break;
            }
        }
        if (overUi(mx, my)) break;
        if (view3d() && (SDL_GetModState() & SDL_KMOD_CTRL)) {  // 3D: Ctrl+wheel tilts
            camTilt_ = std::clamp(camTilt_ - e.wheel.y * 0.06f, render3d::Camera3D::kMinTilt, render3d::Camera3D::kMaxTilt);
            break;
        }
        if (trackpadWheel(e.wheel)) {
            if (dragging_) {  // right button held: vertical scroll zooms (not a click any more)
                rightMoved_ = true;
                const float f = std::exp(std::clamp(e.wheel.y, -10.0f, 10.0f) * 0.06f);
                if (smoothCam() && !view3d()) {
                    camSmooth_.cancelGlide();
                    camSmooth_.zoomBy(f, cam_.zoom, mx, my, render::kMinZoom * ppp_, render::kMaxZoom2D * ppp_);
                } else {
                    zoomAround(f, mx, my);
                }
            } else {
                camSmooth_.cancelGlide();
                panByScroll(e.wheel);
            }
            break;
        }
        if (smoothCam() && !view3d() && !classicUi()) {
            // Smooth camera: the wanted zoom moves, the shown one glides there around the cursor
            // (applyCameraSmoothing). 3D eases its own camera (render3d::Camera3D).
            camSmooth_.cancelGlide();
            camSmooth_.zoomBy(e.wheel.y > 0 ? 1.1f : 1 / 1.1f, cam_.zoom, mx, my, render::kMinZoom * ppp_, render::kMaxZoom2D * ppp_);
            break;
        }
        zoomAround(e.wheel.y > 0 ? 1.1f : 1 / 1.1f, mx, my);
        break;
    }
    case SDL_EVENT_PINCH_BEGIN:
    case SDL_EVENT_PINCH_END: scrollClass_.pinch(double(SDL_GetTicksNS()) / 1e9); break;
    case SDL_EVENT_PINCH_UPDATE:
        scrollClass_.pinch(double(SDL_GetTicksNS()) / 1e9);
        if (!classicUi()) pinchZoom(e.pinch.scale);
        break;
    default: break;
    }
}

bool Session::trackpadWheel(const SDL_MouseWheelEvent& w) {
    using D = Settings::ScrollDevice;
    if (settings_.scrollDevice == D::Trackpad) return true;
    if (settings_.scrollDevice == D::Mouse) return false;
    const render::ScrollKind before = scrollClass_.kind();
    const render::ScrollKind now = scrollClass_.wheel(w.x, w.y, double(SDL_GetTicksNS()) / 1e9);
    if (now != before) SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "scroll device: %s", now == render::ScrollKind::Trackpad ? "trackpad" : "mouse");
    return now == render::ScrollKind::Trackpad;
}

// Pan by a two-finger scroll. SDL already applies the OS scroll direction (natural scrolling) to x / y: y > 0
// is "content moves down", so the view goes up; x > 0 moves the view right. One unit of the precise delta is
// about 10 points of finger travel.
void Session::panByScroll(const SDL_MouseWheelEvent& w) {
    const float unit = 10.0f * windowToPixels(r_) * (float(settings_.scrollRate) / 20.0f);
    const float zoom = classicUi() ? 1.0f : cam_.zoom;
    panView(w.x * unit / zoom, -w.y * unit / zoom, true);
}

// A pinch: `scale` is the change since the last update (> 1 zoom in), around the mouse cursor.
void Session::pinchZoom(float scale) {
    if (!(scale > 0.0f)) return;
    const float f = std::clamp(scale, 0.5f, 2.0f);
    float mx = 0, my = 0;
    SDL_GetMouseState(&mx, &my);
    const float ppp = windowToPixels(r_);
    mx *= ppp;
    my *= ppp;
    if (smoothCam() && !view3d()) {
        camSmooth_.cancelGlide();
        camSmooth_.zoomBy(f, cam_.zoom, mx, my, render::kMinZoom * ppp_, render::kMaxZoom2D * ppp_);
    } else {
        zoomAround(f, mx, my);
    }
}

// Zoom by `factor` keeping the point under (mx, my) (view pixels) in place.
void Session::zoomAround(float factor, float mx, float my) {
    if (view3d()) {
        // Zoom towards the terrain point under the cursor.
        const float oz = cam_.zoom, nz = std::clamp(oz * factor, render::kMinZoom3D * ppp_, render::kMaxZoom3D * ppp_);
        float cx = cam_.x + viewW_ / (2 * oz), cy = cam_.y + viewH_ / (2 * oz), px = 0, py = 0;
        if (view3d()->screenToGround(mx, my, px, py)) {
            cx = px + (cx - px) * (oz / nz);
            cy = py + (cy - py) * (oz / nz);
        }
        cam_.zoom = nz;
        cam_.x = cx - viewW_ / (2 * nz);
        cam_.y = cy - viewH_ / (2 * nz);
        return;
    }
    const float wx = cam_.x + mx / cam_.zoom, wy = cam_.y + my / cam_.zoom;
    const float oldVW = viewW_ / cam_.zoom, oldVH = viewH_ / cam_.zoom;
    cam_.zoom = std::clamp(cam_.zoom * factor, render::kMinZoom * ppp_, render::kMaxZoom2D * ppp_);
    cam_.x = wx - mx / cam_.zoom;
    cam_.y = wy - my / cam_.zoom;
    if (cameraBeyond() && data_) {  // zooming out past the fit: centre the map once (it can be moved off afterwards)
        const float mw = data_->scenario.width * 32.0f, mh = data_->scenario.height * 32.0f;
        const float vw = viewW_ / cam_.zoom, vh = viewH_ / cam_.zoom;
        if (oldVW < mw && vw >= mw) cam_.x = (mw - vw) * 0.5f;
        if (oldVH < mh && vh >= mh) cam_.y = (mh - vh) * 0.5f;
    }
}

// Smooth camera (render/camera_smooth.hpp): one frame of the eased scrolling (want = the held keys'
// / edges' velocity, view-aligned world px per second), the wheel zoom's glide (re-anchored at the
// cursor point every step) and a minimap / group glide. The map-edge clamp in update() follows.
void Session::applyCameraSmoothing(double dt, float wantX, float wantY) {
    const float fdt = float(dt);
    if (wantX != 0 || wantY != 0) camSmooth_.cancelGlide();  // the keys take over
    float dx = 0, dy = 0;
    camSmooth_.scroll(wantX, wantY, fdt, dx, dy);
    if (dx != 0 || dy != 0) panView(dx, dy, true);
    if (camSmooth_.zooming()) {
        if (view3d() || classicUi()) {
            camSmooth_.cancelZoom();
        } else {
            const float z = camSmooth_.zoomStep(cam_.zoom, fdt);
            if (z != cam_.zoom) zoomAround(z / cam_.zoom, camSmooth_.anchorX(), camSmooth_.anchorY());
        }
    }
    if (camSmooth_.gliding()) {
        if (view3d() || classicUi()) camSmooth_.cancelGlide();
        else camSmooth_.glideStep(cam_.x, cam_.y, fdt);
    }
}

// D2K_DEMO_INPUT (recordings, debug): scripted camera input, e.g.
// "0.5:wheel:1:640:400;1.5:keys:right:0.8;3:drag:900:400:500:400:0.25;4.5:minimap:x:y" -
// seconds since the game started : wheel:<notches, + = in>:<x>:<y> (output pixels; the notches
// arrive together) | keys:<left|right|up|down>[+...]:<seconds held> | drag:<x0>:<y0>:<x1>:<y1>:<seconds>
// (a right-button drag at an even speed, released at the end) | minimap:<x>:<y> (a left click
// there). D2K_CAMERA_LOG=<file.csv>: one line per frame (t, dt, camera x / y / zoom, 3D yaw / tilt).
void Session::applyDemoInput(double dt) {
    struct Item { double t; int kind; float a, b, c, d, e; int keys; };
    static const std::vector<Item> items = [] {
        std::vector<Item> v;
        const char* env = std::getenv("D2K_DEMO_INPUT");
        if (!env) return v;
        std::stringstream ss(env);
        std::string it;
        while (std::getline(ss, it, ';')) {
            double t = 0;
            char kind[16] = {}, rest[128] = {};
            if (std::sscanf(it.c_str(), "%lf:%15[^:]:%127s", &t, kind, rest) < 2) continue;
            Item x{t, 0, 0, 0, 0, 0, 0, 0};
            const std::string k = kind;
            if (k == "wheel" && std::sscanf(rest, "%f:%f:%f", &x.a, &x.b, &x.c) == 3) {
                x.kind = 1;
            } else if (k == "keys") {
                char names[64] = {};
                if (std::sscanf(rest, "%63[^:]:%f", names, &x.a) == 2) {
                    const std::string n = names;
                    x.keys = (n.find("left") != std::string::npos ? 1 : 0) | (n.find("right") != std::string::npos ? 2 : 0) |
                             (n.find("up") != std::string::npos ? 4 : 0) | (n.find("down") != std::string::npos ? 8 : 0);
                    x.kind = 2;
                }
            } else if (k == "drag" && std::sscanf(rest, "%f:%f:%f:%f:%f", &x.a, &x.b, &x.c, &x.d, &x.e) == 5) {
                x.kind = 3;
            } else if (k == "minimap" && std::sscanf(rest, "%f:%f", &x.a, &x.b) == 2) {
                x.kind = 4;
            }
            if (x.kind) v.push_back(x);
        }
        SDL_Log("D2K_DEMO_INPUT: %d items", int(v.size()));
        return v;
    }();
    if (!cameraLog_ && cameraLogT_ == 0) {
        if (const char* f = std::getenv("D2K_CAMERA_LOG")) {
            cameraLog_ = std::fopen(f, "w");
            if (cameraLog_) std::fprintf(cameraLog_, "t,dt,x,y,zoom,yaw,tilt\n");
        }
    }
    if (cameraLog_) {
        std::fprintf(cameraLog_, "%.4f,%.4f,%.3f,%.3f,%.4f,%.4f,%.4f\n", cameraLogT_, dt, double(cam_.x), double(cam_.y),
                     double(cam_.zoom / ppp_), double(camYaw_), double(camTilt_));
        std::fflush(cameraLog_);
    }
    cameraLogT_ += dt;
    if (items.empty()) return;
    const double before = demoInputT_, now = demoInputT_ + dt;
    demoInputT_ = now;
    demoKeys_ = 0;
    for (const Item& it : items) {
        SDL_Event ev{};
        if (it.kind == 2 && now > it.t && before < it.t + it.a) demoKeys_ |= std::uint8_t(it.keys);
        if (it.kind == 1 && it.t >= before && it.t < now) {
            SDL_WarpMouseInWindow(SDL_GetRenderWindow(r_), it.b / windowToPixels(r_), it.c / windowToPixels(r_));
            const int n = int(std::lround(std::abs(it.a)));
            ev.type = SDL_EVENT_MOUSE_WHEEL;
            ev.wheel.y = it.a > 0 ? 1.0f : -1.0f;
            ev.wheel.mouse_x = it.b;
            ev.wheel.mouse_y = it.c;
            for (int i = 0; i < std::max(1, n); ++i) handleEvent(ev);
        }
        if (it.kind == 3 && now > it.t && before < it.t + it.e) {
            auto at = [&](double t) {
                const float u = float(std::clamp((t - it.t) / it.e, 0.0, 1.0));
                return std::pair<float, float>{it.a + (it.c - it.a) * u, it.b + (it.d - it.b) * u};
            };
            if (before <= it.t) {
                ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
                ev.button.button = SDL_BUTTON_RIGHT;
                ev.button.down = true;
                ev.button.x = it.a;
                ev.button.y = it.b;
                handleEvent(ev);
            }
            const auto [px, py] = at(std::max(before, it.t));
            const auto [nx, ny] = at(now);
            ev = {};
            ev.type = SDL_EVENT_MOUSE_MOTION;
            ev.motion.x = nx;
            ev.motion.y = ny;
            ev.motion.xrel = nx - px;
            ev.motion.yrel = ny - py;
            handleEvent(ev);
            if (now >= it.t + it.e) {
                ev = {};
                ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
                ev.button.button = SDL_BUTTON_RIGHT;
                ev.button.x = nx;
                ev.button.y = ny;
                handleEvent(ev);
            }
        }
        if (it.kind == 4 && it.t >= before && it.t < now) {
            ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            ev.button.button = SDL_BUTTON_LEFT;
            ev.button.down = true;
            ev.button.x = it.a;
            ev.button.y = it.b;
            handleEvent(ev);
            ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
            ev.button.down = false;
            handleEvent(ev);
        }
    }
}

// ---- Touch (platform/touch_controls.hpp) ----

bool Session::toBattlefield(float& x, float& y) const {
    if (classicUi()) {
        toGame(x, y);
        if (!classic_->inBattlefield(x, y)) return false;
        y -= float(mapTop_);
        return true;
    }
    return x >= 0 && y >= 0 && x < viewW_ && y < viewH_ && !overUi(x, y);
}

Session::TouchZone Session::touchZone(float x, float y) const {
    if (classicUi()) {
        float gx = x, gy = y;
        toGame(gx, gy);
        if (classic_->inBattlefield(gx, gy)) return TouchZone::Battlefield;
        int wx = 0, wy = 0;
        if (classic_->radarToWorld(gx, gy, *world_, playerSide_, wx, wy)) return TouchZone::Radar;
        return TouchZone::Panel;
    }
    const SDL_FPoint p{x, y};
    if (SDL_PointInRectFloat(&p, &minimapArea_)) return TouchZone::Radar;
    if (phone_) {
        if (hud_->inDrawer(x, y) && !hud_->contains(x, y)) return TouchZone::Panel;
        if (hud_->contains(x, y)) return TouchZone::Hud;
        return TouchZone::Battlefield;
    }
    if (overUi(x, y) || x >= viewW_) return TouchZone::Panel;
    return TouchZone::Battlefield;
}

SDL_FRect Session::touchBattlefield() const {
    if (classicUi() && gameW_ > 0 && gameH_ > 0) {
        const SDL_Rect bf = classic_->battlefield();
        const float kx = present_.w / float(gameW_), ky = present_.h / float(gameH_);
        return {present_.x + bf.x * kx, present_.y + bf.y * ky, bf.w * kx, bf.h * ky};
    }
    return {0, 0, float(viewW_), float(viewH_)};
}

bool Session::touchPlacing() const { return placingType_ >= 0 || (cheatMenu_ && cheatMenu_->placing()); }

void Session::touchPan(float dx, float dy) {
    if (classicUi()) {  // window pixels -> game pixels (the original view is 1:1 with the world)
        if (present_.w > 0) dx *= float(gameW_) / present_.w;
        if (present_.h > 0) dy *= float(gameH_) / present_.h;
        panView(-dx, -dy);
        return;
    }
    if (!touchPanning_) {
        touchPanning_ = true;
        camSmooth_.dragBegin();
        camSmooth_.cancelGlide();
    }
    panView(-dx / cam_.zoom, -dy / cam_.zoom);
    camSmooth_.dragSample(-dx / cam_.zoom, -dy / cam_.zoom, double(SDL_GetTicksNS()) / 1e9);
}

void Session::touchPanEnd(bool fling) {
    if (touchPanning_ && fling && smoothCam()) camSmooth_.dragRelease(double(SDL_GetTicksNS()) / 1e9, 6000.0f / cam_.zoom);
    touchPanning_ = false;
}

void Session::touchZoom(float factor, float x, float y) {
    if (classicUi() || !(factor > 0)) return;
    camSmooth_.cancelZoom();  // a pinch follows the fingers 1:1 (direct manipulation)
    zoomAround(factor, x, y);
}

void Session::touchRotate(float radians) {
    // `radians` = the change of the fingers' angle in screen coordinates (y down), positive = clockwise on the screen.
    // A positive camYaw_ turns the CAMERA clockwise, i.e. the world appears to turn counter-clockwise; the fingers
    // grab the map (as in map apps), so a clockwise twist must turn the world clockwise: subtract (was reversed).
    if (view3d()) camYaw_ -= radians;
}

bool Session::touchTapNothing(float x, float y) {
    if (myEndState() != game::GameEnd::None || cursorMode_ != 0 || touchPlacing() || anyUnitSelected()) return false;
    if (!toBattlefield(x, y)) return false;
    float fx = 0, fy = 0;
    screenToWorld(x, y, fx, fy);
    const int wx = int(fx), wy = int(fy);
    int us = -1, ui = -1, bs = -1, bi = -1;
    if (world_->inBounds(wx >> 5, wy >> 5) &&
        (world_->unitAt(wx, wy, us, ui) || world_->buildingAt(wx >> 5, wy >> 5, bs, bi)))
        return false;
    deselectAll();
    return true;
}

bool Session::selectVisibleUnitsOfTypeAt(float x, float y) {
    if (myEndState() != game::GameEnd::None || cursorMode_ != 0 || touchPlacing()) return false;
    if (!toBattlefield(x, y)) return false;
    float fx = 0, fy = 0;
    screenToWorld(x, y, fx, fy);
    int us = -1, ui = -1;
    const game::Unit* hit = world_->unitAt(int(fx), int(fy), us, ui);
    if (!hit || us != playerSide_ || (hit->flags & game::unit_flags::kExcluded)) return false;
    const int type = hit->type;
    deselectAll();
    auto& me = world_->sides()[playerSide_];
    const float x0 = cam_.x, y0 = cam_.y, x1 = cam_.x + viewW_ / cam_.zoom, y1 = cam_.y + viewH_ / cam_.zoom;
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) {
        game::Unit& u = me.units[i];
        if (!u.alive || u.type != type || (u.flags & 0x140)) continue;
        bool on = false;
        if (view3d()) on = unitInScreenBox(u, 0, 0, float(viewW_), float(viewH_));
        else {
            const float px = float(game::fixToPixel(u.posX)), py = float(game::fixToPixel(u.posY));
            on = px >= x0 && px < x1 && py >= y0 && py < y1;
        }
        if (on || i == ui) u.selected = true;
    }
    unitResponse(false);
    return true;
}

void Session::touchCommand(TouchCommand c) {
    if (result_ != SessionResult::None) return;
    game::World& world = *world_;
    const int side = playerSide_;
    const bool ended = myEndState() != game::GameEnd::None;
    auto& me = world.sides()[side];
    switch (c) {
    case TouchCommand::Stop:
        for (int i : world.orderGroup(side)) world.orderStop(side, i);
        break;
    case TouchCommand::Deploy:
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
            if (me.units[i].selected && deployable(world, side, i)) world.orderDeploy(side, i);
        break;
    case TouchCommand::Guard:
        if (world.orderGuardSelected(side)) mentatSpeech("GUARDING", false);
        break;
    case TouchCommand::Deselect:  // three-finger tap / the X button: the original's right click
        if (!ended) {
            cursorMode_ = 0;
            deselectAll();
        }
        break;
    case TouchCommand::TacticalPause:
        toggleTacticalPause();
        break;
    case TouchCommand::Menu:
        if (cheatMenu_ && cheatMenu_->placing()) cheatMenu_->cancelPlacing();
        else if (placingType_ >= 0) placingType_ = -1;
        else if (cursorMode_ != 0) cursorMode_ = 0;
        else if (!ended) setPaused(true);
        break;
    }
}

// Settings::groupNumbers for the renderers (0 off, 1 selected, 2 always); Graphics: Original never
// (the original draws its own digit on selected units). D2K_GROUP_NUMBERS=off|selected|always
// overrides it (screenshots: one-frame runs use the struct default).
int Session::groupNumbersMode() const {
    if (appliedGraphics_ == Settings::Graphics::Original) return 0;
    if (const char* e = std::getenv("D2K_GROUP_NUMBERS")) return static_cast<int>(Settings::groupNumbersFrom(e));
    return static_cast<int>(settings_.groupNumbers);
}

// Settings::infantryScale for the renderers and the picking (ROADMAP 0.0.4 "Infantry size"; render only): 1 in
// Graphics: Original and while the classic view shows the original picture. D2K_INFANTRY_SCALE=1|1.25|1.5 overrides it.
// Graphics: 3D "Infantry: Original sprites" (Settings::infantry3d, GitHub issue #6): the art pack's models stay on
// the vehicles and buildings, the soldiers are billboards of the original sprites. (The PS1 models draw them that
// way anyway: their disc has no infantry.)
bool Session::infantrySprites3d() const {
    return settings_.infantry3d == Settings::Infantry3D::Sprites && settings_.models3d == Settings::Models3D::New;
}

float Session::infantryScaleDrawn() const {
    if (appliedGraphics_ == Settings::Graphics::Original || classicPeek()) return 1.0f;
    if (const char* e = std::getenv("D2K_INFANTRY_SCALE")) return float(Settings::infantryScaleFrom(e)) / 100.0f;
    return float(settings_.infantryScale) / 100.0f;
}

void Session::snapToDrawnInfantry(float& wx, float& wy) const {
    const float s = infantryScaleDrawn();
    if (s <= 1.0f || view3d() || !world_) return;
    // The box MapRenderer::drawSelection draws round a soldier, scaled about the feet (MapRenderer::infantryBox).
    float best = 1e30f, bx = wx, by = wy;
    for (const auto& side : world_->sides())
        for (int i = side.firstUnit; i >= 0; i = side.nextObject(i)) {
            const auto& u = side.units[std::size_t(i)];
            if (!u.alive || (u.flags & 0x1200140) || !world_->unitTemplate(u).isInfantry) continue;
            if ((u.flags & game::unit_flags::kCloaked) && u.side != playerSide_) continue;  // not there for us
            float cx = 0, cy = 0, half = 0;
            render::MapRenderer::infantryBox(float(u.posX) / 65536.0f, float(u.posY - u.posZ) / 65536.0f, s, cx, cy, half);
            const float dx = std::abs(wx - cx), dy = std::abs(wy - cy);
            if (dx > half || dy > half) continue;
            const float d = dx * dx + dy * dy;
            if (d < best) best = d, bx = float(game::fixToPixel(u.posX)), by = float(game::fixToPixel(u.posY));
        }
    wx = bx, wy = by;
}

int Session::syncedDayNight() const {
    if (!mpGame()) return game::kDayNightOff;
    const game::MpStart* m = replay_ ? &replay_->start : data_->start.mp ? &*data_->start.mp : nullptr;
    return m ? m->dayNight : game::kDayNightOff;
}

bool Session::touchGroupUsed(int grp) const { return groups_.used(*world_, playerSide_, grp); }

// ---- Phone layout (render/phone_hud.hpp, docs/ios.md "Phone layout") ----

bool Session::phoneWanted(int ptW, int ptH) const {
    if (classicUi()) return false;
    switch (settings_.touchLayout) {
    case Settings::TouchLayout::Phone: return true;
    case Settings::TouchLayout::Tablet: return false;
    case Settings::TouchLayout::Auto: break;
    }
    return kTouchPlatform && (isPhoneDevice() || std::min(ptW, ptH) < 500);
}

float Session::phoneIconPx() const {
    const auto z = settings_.phoneUiSize;
    return std::round((z == Settings::PhoneUiSize::Tiny ? 22.0f : z == Settings::PhoneUiSize::Normal ? 30.0f : 26.0f) * ppp_);
}

void Session::layoutPhone(int ptW, int ptH) {
    // The drawer is the Sidebar's 160-pixel column at a scale that follows the UI size.
    const auto z = settings_.phoneUiSize;
    const float k = z == Settings::PhoneUiSize::Tiny ? 1.15f : z == Settings::PhoneUiSize::Normal ? 1.45f : 1.3f;
    skin_->setScale(k * ppp_);
    viewW_ = outW_;  // the battlefield is the whole screen
    viewH_ = outH_;
    drawW_ = outW_;
    const auto pt = settings_.panelTransparency;
    const float opacity = pt == Settings::PanelTransparency::Medium ? 0.4f : pt == Settings::PanelTransparency::Light ? 0.65f : 1.0f;
    skin_->setPanelOpacity(opacity, opacity >= 1.0f ? 1.0f : opacity + 0.05f);
    // Safe area (notch / Dynamic Island / home indicator), window points -> output pixels.
    // SDL's safe area is in window coordinates (windowToPixels: = points except on Android, where they are pixels).
    SDL_Rect sa{0, 0, ptW, ptH};
    float saScale = ppp_;
    if (SDL_Window* win = SDL_GetRenderWindow(r_); win && SDL_GetWindowSafeArea(win, &sa) && sa.w > 0 && sa.h > 0)
        saScale = windowToPixels(win);
    else
        sa = SDL_Rect{0, 0, ptW, ptH};
    if (cfg_.safeInsets) {
        const auto& in = *cfg_.safeInsets;
        sa = SDL_Rect{int(in[0]), int(in[1]), std::max(1, ptW - int(in[0] + in[2])), std::max(1, ptH - int(in[1] + in[3]))};
        saScale = ppp_;
    }
    safe_ = SDL_FRect{sa.x * saScale, sa.y * saScale, sa.w * saScale, sa.h * saScale};
    render::PhoneHud::Params p;
    p.outW = outW_;
    p.outH = outH_;
    p.ppp = ppp_;
    p.safe = safe_;
    p.iconPt = phoneIconPx() / ppp_;
    p.maxQuick = z == Settings::PhoneUiSize::Normal ? 5 : 6;
    p.hidden = phoneHidden_;
    p.drawerOpen = phoneDrawer_ && !phoneHidden_;
    p.radarMode = phoneRadar_;
    p.radarActive = world_->radarActive(playerSide_);
    p.radarNavigate = minimapNavigate();
    p.mapW = data_->scenario.width;
    p.mapH = data_->scenario.height;
    p.drawerW = skin_->px(160);
    p.pinned = quickPins_;
    p.counts = &quickCounts_;
    p.cursorMode = cursorMode_;
    p.placing = touchPlacing();
    p.freezeOrder = !quickResort_ && SDL_GetTicksNS() - hudActiveNs_ < 4'000'000'000ull;
    quickResort_ = false;
    hud_->layout(p, *world_, playerSide_);
    minimapArea_ = hud_->radarRect();
    if (minimapArea_.w > 0) minimapArea_ = minimap_->placement(minimapArea_);  // the frame hugs the map
}

float Session::phoneAlpha() const {
    constexpr float kIdle = 0.5f;  // semi-transparent, fading further after 4 s without input
    if (hudIdleForced_) return kIdle;
    if (hudAwakeForced_) return 1.0f;
    const double idle = double(SDL_GetTicksNS() - hudActiveNs_) / 1e9;
    if (idle < 4) return 1.0f;
    if (idle > 5) return kIdle;
    return 1.0f - (1.0f - kIdle) * float(idle - 4);
}

render::UiSkin* Session::phoneSkin() const { return phone_ ? skin_.get() : nullptr; }

void Session::touchActivity() {
    hudActiveNs_ = SDL_GetTicksNS();
    hudIdleForced_ = false;
}

int Session::touchQuickType(float x, float y) const { return phone_ && !phoneHidden_ ? hud_->quickTypeAt(x, y) : -1; }

bool Session::touchQuickPinned(int type) const { return std::find(quickPins_.begin(), quickPins_.end(), type) != quickPins_.end(); }

void Session::touchTogglePin(int type) {
    if (type < 0) return;
    if (const auto f = std::find(quickPins_.begin(), quickPins_.end(), type); f != quickPins_.end()) quickPins_.erase(f);
    else quickPins_.push_back(type);
    quickResort_ = true;  // pins apply at once
    saveQuickBuild();
}

void Session::saveQuickBuild() {
    std::string pins, counts;
    for (int t : quickPins_) pins += (pins.empty() ? "" : ",") + std::to_string(t);
    for (const auto& [t, n] : quickCounts_) counts += (counts.empty() ? "" : ",") + std::to_string(t) + ":" + std::to_string(n);
    settings_.quickBuildPins = pins;
    settings_.quickBuildCounts = counts;
}

bool Session::touchSwipe(float x0, float y0, float dx, float dy) {
    if (!phone_ || phoneHidden_ || std::abs(dx) < 24 * ppp_ || std::abs(dx) < std::abs(dy)) return false;
    if (!phoneDrawer_ && dx < 0 && hud_->onDrawerTab(x0, y0)) {
        phoneDrawer_ = true;
        phoneReopen_ = false;
        return true;
    }
    if (phoneDrawer_ && dx > 0 && (hud_->inDrawer(x0, y0) || hud_->onDrawerTab(x0, y0))) {
        phoneDrawer_ = false;
        phoneReopen_ = false;
        return true;
    }
    return false;
}

bool Session::sidebarLive(float x, float y) const { return (!phone_ || hud_->inDrawer(x, y)) && sidebar_->contains(x, y); }

void Session::phoneSidebarAction(int kind) {
    // The drawer covers the right part of the map: it closes while a building is being placed
    // (and comes back afterwards) and when a palace weapon / air strike wants its target.
    if (kind == render::SidebarAction::BeginPlacement && phoneDrawer_) {
        phoneDrawer_ = false;
        phoneReopen_ = true;
    } else if (kind == render::SidebarAction::TargetWeapon) {
        phoneDrawer_ = false;
    }
}

bool Session::phoneMouseDown(float x, float y, int button) {
    using A = render::PhoneHudAction;
    const A a = hud_->hit(x, y, button);
    game::World& world = *world_;
    const int side = playerSide_;
    const bool ended = myEndState() != game::GameEnd::None;
    switch (a.kind) {
    case A::None: return false;
    case A::Absorb: break;
    case A::Menu:
        if (!ended) setPaused(true);
        break;
    case A::CancelMode:
        if (cheatMenu_ && cheatMenu_->placing()) cheatMenu_->cancelPlacing();
        else if (placingType_ >= 0) placingType_ = -1;
        else cursorMode_ = 0;
        break;
    case A::HideUi: phoneHidden_ = true; break;
    case A::ShowUi: phoneHidden_ = false; break;
    case A::Radar: phoneRadar_ = (phoneRadar_ + 1) % 3; break;
    case A::Drawer:
        phoneDrawer_ = !phoneDrawer_;
        phoneReopen_ = false;
        break;
    case A::BuildUnit: unitIconClick(a.type, false); break;
    case A::CancelUnit: unitIconClick(a.type, true); break;
    case A::Special: {
        // As the sidebar's palace icons: launched when charged; the air strike / Death Hand pick a target.
        const int beh = world.rules().templates->bin.units[a.type].specialBehavior;
        if (!world.unitQueueFor(side, a.type).ready) break;
        if (beh == game::behaviour::kOrnithopter || beh == game::behaviour::kDeathHand) {
            cursorMode_ = beh == game::behaviour::kOrnithopter ? 4 : 5;
            weaponBehaviour_ = beh;
            placingType_ = -1;
            phoneDrawer_ = false;
        } else if (beh == game::behaviour::kSaboteur || beh == game::behaviour::kFremen) {
            world.orderSpecialWeapon(side, beh);
        }
        break;
    }
    case A::Repair:
    case A::Sell: {
        const int mode = a.kind == A::Repair ? 2 : 3;
        cursorMode_ = cursorMode_ == mode ? 0 : mode;
        placingType_ = -1;
        if (cursorMode_) phoneDrawer_ = false;  // the buildings are on the map (the chip cancels the mode)
        break;
    }
    case A::Guard:
        if (world.orderGuardSelected(side)) mentatSpeech("GUARDING", false);
        break;
    case A::Retreat:
        if (world.orderRetreatSelected(side)) mentatSpeech("RETREAT", false);
        break;
    case A::Upgrades:
        if (!world.upgradableBuildings(side).empty() || world.upgradeQueue(side).active) sidebar_->showUpgrades(true);
        break;
    case A::Starport:
        if (world.starportOpen(side)) sidebar_->showStarport(true);
        break;
    }
    return true;
}

void Session::renderPhoneUi(game::World& world) {
    const int side = playerSide_;
    if (phoneReopen_ && placingType_ < 0) {  // placed or cancelled: the drawer comes back
        phoneDrawer_ = true;
        phoneReopen_ = false;
        layout();
    }
    const float a = phoneAlpha();
    // The radar: small, see-through, always on with a working radar (World::radarActive); without one,
    // Minimap without radar: Navigate keeps the box black with the camera rectangle (taps / drags move the view).
    if (minimapArea_.w > 0) {
        minimap_->rebuild(world, side, !radarOn());  // radar off (Minimap without radar: Navigate): black
        const float ra = (phoneRadar_ == 1 ? 0.72f : 0.52f) * (0.6f + 0.4f * a);
        skin_->fill(minimapArea_, render::Colour{0, 0, 0, Uint8(80 * ra)});
        std::vector<SDL_FPoint> footprint;
        if (minimap_->zoom() > 1.0f) minimap_->resetZoom();  // (the phone layout has no minimap zoom)
        minimap_->draw(minimapArea_, cam_, viewW_, viewH_, ra, false, viewFootprint3D(footprint) ? &footprint : nullptr);
        if (radarOn()) radarAlarm_.draw(r_, minimap_->placement(minimapArea_), world.width(), world.height());
        skin_->outline(minimapArea_, render::Colour{255, 236, 200, Uint8(110 * ra)}, std::max(1.0f, std::round(ppp_)));
    }
    if (hud_->drawerRect().w > 0) {
        hud_->drawDrawer(world, side, sidebar_->upgradesShown(), sidebar_->starportShown(), mouseX_, mouseY_);
        sidebar_->extendedQueue = ruleExtendedQueue();
        sidebar_->incomePerMin = -1;  // (the phone layout samples no income)
        sidebar_->draw(hud_->sidebarArea(), world, side, mouseX_, mouseY_);
    }
    hud_->draw(world, side, a, ruleExtendedQueue());
    if (!paused_ && myEndState() == game::GameEnd::None && sidebarLive(mouseX_, mouseY_))
        sidebar_->drawTooltip(mouseX_, mouseY_, world, side, float(outW_), float(outH_));
}

// D2K_CAMERA_MOVE (recordings, debug): a scripted camera move over the first seconds of the game,
// e.g. "secs=8,yaw=-30:30,tilt=40:55,zoom=2:2.6,at=10:9:14:12" (wait=S: start after S seconds) - each key optional, from:to eased
// (smoothstep); at = view centre in cells (x0:y0:x1:y1); zoom is ignored by Graphics: Original.
void Session::applyCameraMove(double dt) {
    static const struct Move {
        bool on = false;
        double secs = 10, wait = 0;
        bool yaw = false, tilt = false, zoom = false, at = false;
        float yaw0 = 0, yaw1 = 0, tilt0 = 0, tilt1 = 0, zoom0 = 1, zoom1 = 1, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    } mv = [] {
        Move m;
        const char* e = std::getenv("D2K_CAMERA_MOVE");
        if (!e) return m;
        m.on = true;
        std::string s = e;
        std::size_t p = 0;
        while (p < s.size()) {
            std::size_t q = s.find(',', p);
            if (q == std::string::npos) q = s.size();
            const std::string kv = s.substr(p, q - p);
            p = q + 1;
            const std::size_t eq = kv.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            float a = 0, b = 0, c = 0, d = 0;
            if (k == "secs") m.secs = std::max(0.01, std::atof(v.c_str()));
            else if (k == "wait") m.wait = std::max(0.0, std::atof(v.c_str()));
            else if (k == "yaw" && std::sscanf(v.c_str(), "%f:%f", &a, &b) == 2) { m.yaw = true; m.yaw0 = a; m.yaw1 = b; }
            else if (k == "tilt" && std::sscanf(v.c_str(), "%f:%f", &a, &b) == 2) { m.tilt = true; m.tilt0 = a; m.tilt1 = b; }
            else if (k == "zoom" && std::sscanf(v.c_str(), "%f:%f", &a, &b) == 2) { m.zoom = true; m.zoom0 = a; m.zoom1 = b; }
            else if (k == "at" && std::sscanf(v.c_str(), "%f:%f:%f:%f", &a, &b, &c, &d) == 4) {
                m.at = true; m.x0 = a; m.y0 = b; m.x1 = c; m.y1 = d;
            }
        }
        SDL_Log("D2K_CAMERA_MOVE: %s", e);
        return m;
    }();
    if (!mv.on) return;
    cameraMoveT_ += dt;
    if (cameraMoveT_ < mv.wait) return;  // wait=S: the camera stays as it starts for S seconds
    const float t = float(std::clamp((cameraMoveT_ - mv.wait) / mv.secs, 0.0, 1.0)), u = t * t * (3 - 2 * t);
    auto lerp = [u](float a, float b) { return a + (b - a) * u; };
    if (mv.yaw) camYaw_ = render3d::radians(lerp(mv.yaw0, mv.yaw1));
    if (mv.tilt) camTilt_ = render3d::radians(std::clamp(lerp(mv.tilt0, mv.tilt1), 0.0f, 66.0f));
    const float cx = cam_.x + viewW_ / (2 * cam_.zoom), cy = cam_.y + viewH_ / (2 * cam_.zoom);
    if (mv.zoom && !classicUi()) cam_.zoom = lerp(mv.zoom0, mv.zoom1) * ppp_;
    const float nx = mv.at ? lerp(mv.x0, mv.x1) * 32.0f : cx, ny = mv.at ? lerp(mv.y0, mv.y1) * 32.0f : cy;
    cam_.x = nx - viewW_ / (2 * cam_.zoom);
    cam_.y = ny - viewH_ / (2 * cam_.zoom);
}

// D2K_DEMO_CLICKS (recordings, debug): scripted mouse clicks through handleEvent, e.g.
// "0.5:L:400:300;1.2:R:900:120:ctrl" = seconds since the game started : L / R : output-pixel
// position : optional ctrl / alt / shift / amove (amove: the attack-move key, as if A was
// pressed just before), or double for the second click of a double-click. Each sends a press and release.
void Session::applyDemoClicks(double dt) {
    struct Click { double t; int button; float x, y; SDL_Keymod mod; bool attackMove, doubleClick; };
    static std::vector<Click> clicks = [] {
        std::vector<Click> v;
        const char* e = std::getenv("D2K_DEMO_CLICKS");
        if (!e) return v;
        std::stringstream ss(e);
        std::string item;
        while (std::getline(ss, item, ';')) {
            double t = 0;
            char b = 'L';
            float x = 0, y = 0;
            char mods[32] = {};
            const int n = std::sscanf(item.c_str(), "%lf:%c:%f:%f:%31s", &t, &b, &x, &y, mods);
            if (n < 4) continue;
            SDL_Keymod m = SDL_KMOD_NONE;
            const std::string ms = n == 5 ? mods : "";
            if (ms.find("ctrl") != std::string::npos) m |= SDL_KMOD_LCTRL;
            if (ms.find("alt") != std::string::npos) m |= SDL_KMOD_LALT;
            if (ms.find("shift") != std::string::npos) m |= SDL_KMOD_LSHIFT;
            v.push_back({t, b == 'R' ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT, x, y, m, ms.find("amove") != std::string::npos, ms == "double"});
        }
        SDL_Log("D2K_DEMO_CLICKS: %d clicks", int(v.size()));
        return v;
    }();
    if (clicks.empty()) return;
    const double before = demoClickT_;
    demoClickT_ += dt;
    for (const Click& c : clicks) {
        if (!(c.t >= before && c.t < demoClickT_)) continue;
        const SDL_Keymod old = SDL_GetModState();
        SDL_SetModState(c.mod);
        SDL_Event ev{};
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.x = c.x;
        ev.motion.y = c.y;
        handleEvent(ev);
        ev = {};
        if (c.attackMove && ruleAttackMove()) attackMoveArmed_ = true;
        ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        ev.button.button = Uint8(c.button);
        ev.button.clicks = c.doubleClick ? 2 : 1;
        ev.button.down = true;
        ev.button.x = c.x;
        ev.button.y = c.y;
        handleEvent(ev);
        ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
        ev.button.down = false;
        handleEvent(ev);
        SDL_SetModState(old);
    }
}

void Session::update() {
    updateStartNs_ = SDL_GetTicksNS();
    if (net_ && world_) net_->sampleFrame(world_->gameTicks(), netWaitTotalNs_ +
        (netWaitSinceNs_ ? updateStartNs_ - netWaitSinceNs_ : 0));
    syncGraphics();
    layout();
    // The armed attack-move ends with the selection, a menu, or the rule going off.
    if (attackMoveArmed_ && (paused_ || cheatsOpen_ || !ruleAttackMove() || !anyUnitSelected())) attackMoveArmed_ = patrolArmed_ = false;
    if (!attackMoveArmed_) patrolArmed_ = false;
    if (wallDrag_ && (paused_ || placingType_ < 0 || !(SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK))) wallDrag_ = false;
    if (world_ && !world_->multiplayer()) {  // (multiplayer: lobby rules, kept by the World)
        world_->rallyPointsEnabled = settings_.rallyPoints;  // "Factory rally points" (not original)
        // "Order limit" (not original): applies to the next order at once.
        world_->setOrderUnitLimit(settings_.unlimitedOrders ? 0 : game::kOrderUnitsOriginal);
    }
    const Uint64 now = SDL_GetTicksNS();
    // Long stalls (window drag, breakpoints) are not caught up.
    const double dt = fixedStep_ > 0 ? fixedStep_ : std::min(0.25, double(now - last_) / 1e9);
    last_ = now;
    if (render::FrameProbe::get().on) render::FrameProbe::get().add("dt", Uint64(dt * 1e9) + 1);
    if (out_->ok()) snd_.update(*out_, sfxVolume());  // FUN_0046faa0: next queued speech
    if (paused_) {
        if (net_) stepSimulation(dt);  // a network game runs on behind the local pause menu
        return;
    }
    const GameData& g = *data_;
    const bool* keys = SDL_GetKeyboardState(nullptr);
    // ScrollRate px per original frame, scaled to real time (0x4433a0 scrolls by ScrollRate per
    // frame when the cursor touches a screen edge (fullscreen) or a scroll key is held).
    // Original UI: ScrollRate is in game pixels (= world pixels at its 1:1 scale), so the integer
    // display scale must not slow the scroll down; Enhanced keeps screen pixels at any zoom.
    const float rate = settings_.scrollPixelsPerSecond() / (classicUi() ? 1.0f : cam_.zoom / ppp_);  // world px / s
    const float speed = rate * float(dt);
    // Fullscreen edge scrolling against the display edges (platform/pointer.hpp): also works
    // with the pointer in the notch / menu-bar band above the content area.
    ScreenEdges se;
    const bool edges = screenEdges(SDL_GetRenderWindow(r_), se, settings_.fullscreen);
    applyDemoInput(dt);  // D2K_DEMO_INPUT (recordings): wheel / held arrows / drags
    const bool kl = keys[SDL_SCANCODE_LEFT] || (demoKeys_ & 1), kr = keys[SDL_SCANCODE_RIGHT] || (demoKeys_ & 2);
    const bool ku = keys[SDL_SCANCODE_UP] || (demoKeys_ & 4), kd = keys[SDL_SCANCODE_DOWN] || (demoKeys_ & 8);
    const bool el = edges && se.left, er = edges && se.right, eu = edges && se.up, ed = edges && se.down;
    const float wantX = ((kr || er) ? 1.0f : 0.0f) - ((kl || el) ? 1.0f : 0.0f), wantY = ((kd || ed) ? 1.0f : 0.0f) - ((ku || eu) ? 1.0f : 0.0f);
    if (smoothCam()) {
        applyCameraSmoothing(dt, wantX * rate, wantY * rate);
    } else {
        camSmooth_.reset();
        panView(wantX * speed, wantY * speed, true);
    }
    applyCameraMove(dt);  // D2K_CAMERA_MOVE (recordings)
    applyDemoClicks(dt);  // D2K_DEMO_CLICKS (recordings)
    if (r3d_) {  // 3D: turn / tilt keys (keybindings.cpp; Smooth camera: the rates ease in / out)
        const float fdt = float(dt);
        // (not while typing a chat line / on the cheats page)
        int nKeys = 0;
        SDL_GetKeyboardState(&nKeys);
        const KeyContext kc = keyContext();
        const bool typing = chatOpen_ || cheatsOpen_;
        auto held = [&](KeyAction a) { return !typing && actionHeld(a, keys, nKeys, kc); };
        const float turn = (held(KeyAction::TurnRight) ? 1.6f : 0.0f) - (held(KeyAction::TurnLeft) ? 1.6f : 0.0f);
        const float tilt = (held(KeyAction::TiltDown) ? 0.8f : 0.0f) - (held(KeyAction::TiltUp) ? 0.8f : 0.0f);
        camYaw_ += smoothCam() ? camSmooth_.turn(turn, fdt) : turn * fdt;
        camTilt_ = std::clamp(camTilt_ + (smoothCam() ? camSmooth_.tilt(tilt, fdt) : tilt * fdt), render3d::Camera3D::kMinTilt,
                              render3d::Camera3D::kMaxTilt);
        r3d_->constrainPose(camYaw_, camTilt_);  // sprites: north up, modest tilt (docs/3d-mode.md)
    }
    if (view3d()) {
        // 3D: keep the view centre inside the map by the view's half extent turned with the yaw
        // (the screen width lies along world x at yaw 0, along world y at 90), so every edge stays
        // reachable (minimap clicks land) whichever way the camera faces. Yaw 0 on a map larger
        // than the view is the 2D clamp; a smaller map is centred.
        const float hw = viewW_ / (2 * cam_.zoom), hh = viewH_ / (2 * cam_.zoom);
        const float offX = hw, offY = hh;
        render::PanRange rx, ry;
        camera3dCentreRange(rx, ry);
        const float lx = std::clamp(cam_.x + offX, rx.lo, rx.hi), ly = std::clamp(cam_.y + offY, ry.lo, ry.hi);
        // Smooth camera: the momentum is in screen space and panView already slides along the edge, so it is
        // not stopped here (it used to be, which killed the slide along the edge too).
        cam_.x = lx - offX;
        cam_.y = ly - offY;
        // A map that fits on screen stays fully on screen (the projected corners decide; perspective).
        if (settings_.sandstormShroud() && view3d()->ready()) {
            float minx, maxx, miny, maxy;
            if (mapScreenBox3d(minx, maxx, miny, maxy) && maxx - minx <= viewW_ && maxy - miny <= viewH_) {
                const float dsx = minx < 0 ? -minx : maxx > viewW_ ? viewW_ - maxx : 0.0f;
                const float dsy = miny < 0 ? -miny : maxy > viewH_ ? viewH_ - maxy : 0.0f;
                float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                if ((dsx != 0 || dsy != 0) && view3d()->screenToGround(viewW_ * 0.5f, viewH_ * 0.5f, x0, y0) &&
                    view3d()->screenToGround(viewW_ * 0.5f - dsx, viewH_ * 0.5f - dsy, x1, y1)) {
                    cam_.x += x1 - x0;
                    cam_.y += y1 - y0;
                }
            }
        }
    } else {
        const float bx = cam_.x, by = cam_.y;
        clampCamera(cam_, g.scenario, viewW_, viewH_, cameraBeyond());
        if (cam_.x != bx) camSmooth_.stopX();
        if (cam_.y != by) camSmooth_.stopY();
    }
    // Scroll arrows (0x4433a0): the screen edge (fullscreen, or the window's inner edge), the scroll keys;
    // the crossed-out arrow when the view is already at that edge.
    {
        scrollDy_ = (ed || kd) ? 1 : (eu || ku) ? -1 : 0;
        scrollDx_ = (er || kr) ? 1 : (el || kl) ? -1 : 0;
        float minX, maxX, minY, maxY;
        cameraRange(g.scenario.width * 32.0f, viewW_ / cam_.zoom, cameraBeyond(), minX, maxX);
        cameraRange(g.scenario.height * 32.0f, viewH_ / cam_.zoom, cameraBeyond(), minY, maxY);
        scrollBlockedX_ = scrollDx_ > 0 ? cam_.x >= maxX : cam_.x <= minX;
        scrollBlockedY_ = scrollDy_ > 0 ? cam_.y >= maxY : cam_.y <= minY;
    }

    // Tactical pause (not original): the camera above keeps moving, the simulation holds - no tick,
    // and the accumulator (the interpolation phase, the effect / lighting clocks) keeps its value.
    if (tacticalPaused_ && !tacticalPauseAvailable()) tacticalPaused_ = false;  // turned off / the game ended
    if (tacticalPaused_) return;

    stepSimulation(dt);
}

// The model ticks owed for `dt` seconds. Networked (Phase B): the local orders go into the
// lockstep and a tick runs only when every player's orders for it are here; the frame keeps
// drawing while it waits.
void Session::stepSimulation(double dt) {
    game::World& world = *world_;
    const GameData& g = *data_;
    net::NetSession* ns = net_ ? net_->session.get() : nullptr;
    const std::uint64_t nowMs = SDL_GetTicks();
    if (ns) {
        ns->poll(nowMs);
        ns->collect(world);
        if (netWaitSinceNs_ && (ns->canTick(world) || ns->paused() || ns->saveDue() || ns->state() != net::NetSession::State::Running)) {
            netWaitTotalNs_ += SDL_GetTicksNS() - netWaitSinceNs_;
            netWaitSinceNs_ = 0;
        }
    }
    // Fixed-timestep simulation at the GameSpeed tick rate (RecalcModelRate 0x45b610 spreads
    // that many ticks evenly over each second of frames).
    // A network game paces itself: a little slower when this machine runs ahead of the slowest peer (no stop-and-go).
    // A replay runs at the viewer's speed.
    tickAccumulator_ += dt * ruleTicksPerSecond() * (ns ? ns->paceFactor(nowMs) : 1.0) * (replayPlayer_ ? replaySpeedFactor() : 1.0);
    bool minimapDirty = false;
    for (int n = 0; tickAccumulator_ >= 1.0 && n < (replayPlayer_ ? 80 : 10); ++n) {
        if (replayPlayer_ && replayPlayer_->done(world)) {
            tickAccumulator_ = 0;
            break;
        }
        if (ns && !ns->canTick(world)) {
            if (!netWaitSinceNs_ && ns->state() == net::NetSession::State::Running && !ns->paused() && !ns->saveDue())
                netWaitSinceNs_ = SDL_GetTicksNS();
            tickAccumulator_ = std::min(tickAccumulator_, 1.5);  // waiting: at most a one-tick catch-up afterwards, no burst
            break;
        }
        motion_.beforeTick(world);
        if (cfg_.vfxDemo)
            vfxDemoTick(world, cfg_.at ? cfg_.at->first * 32 : world.width() * 16, cfg_.at ? cfg_.at->second * 32 : world.height() * 16);
        {
            render::FrameProbe::Scope ps("tick");
            ++render::FrameProbe::get().ticks;
            if (ns) {
                // D2K_MP_SCRIPT=1 (screenshots / checks of windowed network games): scripted orders for this player's
                // side (the co-op partner script for a second player on a shared side); D2K_MP_PING=T: a ping at tick T.
                static const bool mpScript = std::getenv("D2K_MP_SCRIPT") != nullptr;
                static const int mpPingAt = std::getenv("D2K_MP_PING") ? std::atoi(std::getenv("D2K_MP_PING")) : -1;
                if (mpScript) {
                    if (ns->localPlayer() > 0 && ns->start().sideOf(0) == playerSide_) game::coopPartnerOrders(world, playerSide_, world.gameTicks());
                    else game::mpScriptedOrders(world, playerSide_, world.gameTicks());
                }
                if (mpPingAt >= 0 && world.gameTicks() == static_cast<std::uint32_t>(mpPingAt)) {
                    float wx = 0, wy = 0;
                    screenToWorld(viewW_ * 0.5f, viewH_ * 0.45f, wx, wy, false);
                    ns->sendPing(int(wx), int(wy));
                    netPings_.push_back({wx, wy, ns->localPlayer(), SDL_GetTicks()});
                }
                net_->measuredStep(world);
                netRecordOrders();
            } else if (replayPlayer_) {
                (void)world.takeOrders();  // (the viewer's clicks give no orders)
                replayPlayer_->step(world);
            } else {
                if (cfg_.killX >= 0)  // D2K_KILL_AT_TICK=N (check): destroy --kill-building's target at tick N, mid-run
                    if (const char* kt = std::getenv("D2K_KILL_AT_TICK"))
                        if (world.gameTicks() == static_cast<std::uint32_t>(std::atoi(kt))) {
                            int ks = -1, ki = -1;
                            if (world.buildingAt(cfg_.killX, cfg_.killY, ks, ki)) {
                                if (std::getenv("D2K_KILL_SELL")) world.orderSellBuilding(ks, ki);  // sell instead of destroy
                                else world.destroyBuilding(world.sides()[ks].buildings[ki], false);
                            }
                            SDL_Log("--kill-building %d %d at tick %d: %s", cfg_.killX, cfg_.killY, std::atoi(kt), ks >= 0 ? "destroyed" : "no building there");
                        }
                // D2K_SPAWN_AT="tick:side:type:tx:ty[;...]" (check): cheat-spawn a building at that game tick (sticky pad shots).
                if (const char* sp = std::getenv("D2K_SPAWN_AT")) {
                    int st = 0, ss = 0, sty = 0, sx = 0, sy = 0, used = 0;
                    while (std::sscanf(sp, "%d:%d:%d:%d:%d%n", &st, &ss, &sty, &sx, &sy, &used) == 5) {
                        if (world.gameTicks() == static_cast<std::uint32_t>(st)) {
                            const bool ok = world.orderCheatSpawnBuilding(ss, sty, sx, sy, false);
                            SDL_Log("D2K_SPAWN_AT: type %d at %d,%d: %s", sty, sx, sy, ok ? "ordered" : "refused");
                        }
                        sp += used;
                        if (*sp == ';') ++sp;
                    }
                }
                world.tick();
            }
        }
        if (world.gameTicks() % 10 == 0) minimapDirty = true;
        for (const auto& m : world.messages()) {
            // A mission .ini [Text] entry replaces the string (show-message-event.c).
            const auto custom = g.missionText.find(m.textId);
            const std::string* limit = m.textId == game::kTextReachedUnitLimit ? g.text.findNoCase("ReachedUnitLimit") : nullptr;
            const std::string txt = m.textId == game::kTextReachedUnitLimit
                                        ? (limit ? *limit : std::string("You may not build any more units or buildings at this time."))
                                    : custom != g.missionText.end() ? custom->second
                                    : m.textId >= 0 && m.textId < int(g.text.entries.size())
                                        ? g.text.entries[m.textId].second
                                        : "(message " + std::to_string(m.textId) + ")";
            messageLog_.push_back({txt, world.gameTicks() + 400});
        }
        world.clearMessages();
        // Community extended events: Change Viewport / Play Music requests.
        if (auto& req = world.extUiRequests(); req.viewport || !req.music.empty()) {
            if (req.viewport) {
                const float vw = viewW_ / cam_.zoom, vh = viewH_ / cam_.zoom;
                cam_.x = req.viewportCentred ? req.viewportX - vw / 2 : float(req.viewportX);
                cam_.y = req.viewportCentred ? req.viewportY - vh / 2 : float(req.viewportY);
                cam_.x = std::clamp(cam_.x, 0.0f, std::max(0.0f, g.scenario.width * 32.0f - vw));
                cam_.y = std::clamp(cam_.y, 0.0f, std::max(0.0f, g.scenario.height * 32.0f - vh));
            }
            if (!req.music.empty()) musicRequest_ = req.music;
            req = {};
        }
        playSoundEvents(world);
        tickAccumulator_ -= 1.0;
    }
    if (minimapDirty) {
        render::FrameProbe::Scope ps("minimap");
        minimap_->rebuild(world, playerSide_);
    }
    if (ns) {
        ns->flush(nowMs);
        netEvents();  // (a stamped save is written here, before the next tick)
        updateEndMovie(*ns);
        if (ns->canTick(world) || ns->state() != net::NetSession::State::Running) {
            if (tickAccumulator_ >= 1.0) tickAccumulator_ -= std::floor(tickAccumulator_);
        }
        return;
    }
    if (tickAccumulator_ >= 1.0) tickAccumulator_ -= std::floor(tickAccumulator_);  // fell behind: drop
}

// Placement cursor: per footprint cell, the original DATA.R16 markers (Display__DrawPlacementMarkers
// 0x4285c0: buildable / non-buildable stripes) in Original mode, tinted squares in Enhanced.
void Session::drawWeaponRanges(const game::World& world, const render::Camera& cam) {
    const Uint64 nowMs = SDL_GetTicks();
    const float pulse = 0.85f + 0.15f * std::sin(float(nowMs) * 0.006f);
    const int dashShift = int((nowMs / 180) % 4);
    auto draw = [&](int tileX, int tileY, std::uint32_t range, bool dashed, render::Colour col) {
        const float radius = float(range & 0xffff);
        if (radius <= 0.f) return;
        // Both attack checks measure between tile centres.
        const float cx = tileX * 32.f + 16.f, cy = tileY * 32.f + 16.f;
        constexpr int segments = 96;
        static const auto circle = [] {
            std::array<SDL_FPoint, segments + 1> points{};
            for (int i = 0; i < segments; ++i) {
                const float angle = 6.28318530718f * float(i) / float(segments);
                points[i] = {std::cos(angle), std::sin(angle)};
            }
            points.back() = points.front();
            return points;
        }();
        std::array<SDL_FPoint, segments + 1> line{}, shadow{};
        int count = 0;
        const Uint8 lineA = Uint8(std::clamp(int(float(col.a) * pulse), 0, 255));
        const Uint8 shadowA = Uint8(std::clamp(int(float(col.a) * 0.72f * pulse), 0, 200));
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        auto stroke = [&] {
            if (count > 1) {
                SDL_SetRenderDrawColor(r_, 28, 22, 14, shadowA);
                SDL_RenderLines(r_, shadow.data(), count);
                SDL_SetRenderDrawColor(r_, col.r, col.g, col.b, lineA);
                SDL_RenderLines(r_, line.data(), count);
            }
            count = 0;
        };
        for (int i = 0; i <= segments; ++i) {
            // Three connected segments followed by one gap (gently marching when dashed).
            if (dashed && i && ((i + dashShift) % 4) == 0) stroke();
            const auto& p = circle[i];
            const float x = cx + radius * p.x, y = cy + radius * p.y;
            SDL_FPoint screen{(x - cam.x) * cam.zoom, (y - cam.y) * cam.zoom};
            if (view3d() && !view3d()->worldToScreen(x, y, 1.f, screen.x, screen.y)) {
                stroke();
                continue;
            }
            line[count] = screen;
            shadow[count++] = {screen.x, screen.y + 1.f};
        }
        stroke();
    };
    auto drawTurret = [&](int type, int x, int y, bool validPlacement) {
        if (world.rules().templates->bin.buildings[type].specialBehavior != game::building_behaviour::kTurret) return;
        std::uint32_t range = 0, aaRange = 0;
        const render::Colour mainCol = validPlacement ? render::Colour{255, 215, 120, 235} : render::Colour{255, 95, 78, 210};
        if (world.buildingWeaponRange(type, false, range)) draw(x, y, range, false, mainCol);
        if (world.buildingWeaponRange(type, true, aaRange) && aaRange > 0 && aaRange != range)
            draw(x, y, aaRange, true, validPlacement ? render::Colour{120, 210, 255, 195} : render::Colour{255, 120, 100, 165});
    };
    if (placingType_ >= 0) {
        if (mouseX_ >= 0 && mouseX_ < viewW_ && mouseY_ >= 0 && mouseY_ < viewH_ && !overUi(mouseX_, mouseY_)) {
            const auto [x, y] = placementTile(mouseX_, mouseY_);
            const bool valid = world.canPlaceBuilding(playerSide_, placingType_, x, y);
            drawTurret(placingType_, x, y, valid);
        }
        return;
    }
    const auto& side = world.sides()[playerSide_];
    bool buildingSelected = false;
    for (int i = side.firstBuilding; i != -1; i = side.nextObject(i)) {
        const auto& b = side.buildings[i];
        if (b.selected && b.health > 0) {
            buildingSelected = true;
            drawTurret(b.type, b.tileX, b.tileY, true);
        }
    }
    if (buildingSelected) return;
    // Show dashed weapon range rings for small squads (up to 4 selected armed units).
    std::array<const game::Unit*, 4> armedSel{};
    int armedCount = 0;
    for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
        const auto& u = side.units[i];
        if (!u.selected || u.health <= 0) continue;
        std::uint32_t r = 0;
        if (!world.unitWeaponRange(u, false, r) || !r) continue;
        if (armedCount >= 4) return;
        armedSel[armedCount++] = &u;
    }
    const Uint8 squadAlpha = armedCount == 1 ? 230 : 145;
    for (int i = 0; i < armedCount; ++i) {
        const game::Unit& u = *armedSel[i];
        std::uint32_t range = 0, aaRange = 0;
        if (world.unitWeaponRange(u, false, range) && range)
            draw(u.blockFromX, u.blockFromY, range, true, render::Colour{255, 215, 120, squadAlpha});
        if (armedCount == 1 && world.unitWeaponRange(u, true, aaRange) && aaRange > 0 && aaRange != range)
            draw(u.blockFromX, u.blockFromY, aaRange, true, render::Colour{120, 210, 255, 185});
    }
}

void Session::drawSuperweaponReticle(const render::Camera& cam) {
    if (classicUi() || (cursorMode_ != 4 && cursorMode_ != 5)) return;
    if (mouseX_ < 0 || mouseX_ >= viewW_ || mouseY_ < 0 || mouseY_ >= viewH_ || overUi(mouseX_, mouseY_)) return;
    if (beyondMap(mouseX_, mouseY_)) return;
    float wx = 0, wy = 0;
    screenToWorld(mouseX_, mouseY_, wx, wy, false);
    const Uint64 nowMs = SDL_GetTicks();
    const float t = float(nowMs) * 0.001f;
    const float pulse = 0.5f + 0.5f * std::sin(t * 7.5f);
    const bool deathHand = (cursorMode_ == 5);
    const auto project = [&](float x, float y, SDL_FPoint& out) {
        if (view3d()) return view3d()->worldToScreen(x, y, 1.5f, out.x, out.y);
        out = {(x - cam.x) * cam.zoom, (y - cam.y) * cam.zoom};
        return true;
    };
    auto drawCircle = [&](float rad, render::Colour col, bool dashed, float phaseRad) {
        constexpr int kSeg = 64;
        std::array<SDL_FPoint, kSeg + 1> pts{};
        int count = 0;
        auto flush = [&] {
            if (count > 1) {
                SDL_SetRenderDrawColor(r_, col.r, col.g, col.b, col.a);
                SDL_RenderLines(r_, pts.data(), count);
            }
            count = 0;
        };
        for (int i = 0; i <= kSeg; ++i) {
            if (dashed && i && (i % 4 == 0)) flush();
            const float a = phaseRad + 6.2831853f * float(i) / float(kSeg);
            SDL_FPoint p{};
            if (!project(wx + rad * std::cos(a), wy + rad * std::sin(a), p)) { flush(); continue; }
            pts[count++] = p;
        }
        flush();
    };

    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
    const float wavePhase = std::fmod(t * 1.15f, 1.0f);
    const float waveFade = 1.0f - wavePhase;
    if (deathHand) {
        // Outer scatter/blast zone (~4 tiles) + expanding impact wave + inner impact bullseye + rotating crosshair ticks.
        drawCircle(128.0f, render::Colour{255, 86, 52, Uint8(145 + 75 * pulse)}, true, t * 0.65f);
        drawCircle(48.0f + 80.0f * wavePhase, render::Colour{255, 196, 120, Uint8(std::clamp(int(waveFade * 185.0f), 0, 185))}, false, 0.0f);
        drawCircle(48.0f, render::Colour{255, 165, 90, Uint8(170 + 70 * pulse)}, false, 0.0f);
        for (int k = 0; k < 4; ++k) {
            const float a = t * 0.9f + float(k) * 1.5707963f;
            SDL_FPoint p0{}, p1{};
            if (project(wx + 54.0f * std::cos(a), wy + 54.0f * std::sin(a), p0) &&
                project(wx + 136.0f * std::cos(a), wy + 136.0f * std::sin(a), p1)) {
                SDL_SetRenderDrawColor(r_, 255, 110, 72, Uint8(165 + 70 * pulse));
                SDL_RenderLine(r_, p0.x, p0.y, p1.x, p1.y);
            }
        }
    } else {
        // Ornithopter airstrike zone (~2.5 tiles) + expanding pulse wave + sweeping directional flight chevrons.
        drawCircle(80.0f, render::Colour{255, 196, 76, Uint8(150 + 80 * pulse)}, true, -t * 0.7f);
        drawCircle(24.0f + 56.0f * wavePhase, render::Colour{255, 224, 130, Uint8(std::clamp(int(waveFade * 175.0f), 0, 175))}, false, 0.0f);
        drawCircle(24.0f, render::Colour{255, 232, 140, Uint8(180 + 60 * pulse)}, false, 0.0f);
        const float sweep = std::fmod(t * 96.0f, 128.0f) - 64.0f;
        for (float off : {-26.0f, 0.0f, 26.0f}) {
            const float cx = wx + sweep + off;
            SDL_FPoint tip{}, l{}, ri{};
            if (project(cx + 12.0f, wy, tip) && project(cx - 6.0f, wy - 10.0f, l) && project(cx - 6.0f, wy + 10.0f, ri)) {
                SDL_SetRenderDrawColor(r_, 255, 215, 110, Uint8(140 + 80 * pulse));
                SDL_RenderLine(r_, l.x, l.y, tip.x, tip.y);
                SDL_RenderLine(r_, ri.x, ri.y, tip.x, tip.y);
            }
        }
    }
}

void Session::drawOffscreenThreat(const render::Camera& cam) {
    threatArrowRect_ = {};
    if (classicUi() || paused_ || !radarOn() || radarAlarm_.x < 0 || viewW_ <= 64 || viewH_ <= 64) return;
    const Uint64 nowMs = SDL_GetTicks();
    if (nowMs < radarAlarm_.lastHit || nowMs - radarAlarm_.lastHit >= 4500) return;

    float sx = 0.0f, sy = 0.0f;
    bool projected = false;
    if (view3d()) {
        projected = view3d()->worldToScreen(float(radarAlarm_.x), float(radarAlarm_.y), 0.0f, sx, sy) &&
                    std::isfinite(sx) && std::isfinite(sy);
    } else {
        sx = (float(radarAlarm_.x) - cam.x) * cam.zoom;
        sy = (float(radarAlarm_.y) - cam.y) * cam.zoom;
        projected = true;
    }
    if (projected && sx >= 0.0f && sx <= float(viewW_) && sy >= 0.0f && sy <= float(viewH_)) return;

    const float cx = float(viewW_) * 0.5f, cy = float(viewH_) * 0.5f;
    float dx = 0.0f, dy = 0.0f;
    if (projected) {
        dx = sx - cx;
        dy = sy - cy;
    } else {
        const float wx = float(radarAlarm_.x) - (cam.x + float(viewW_) / (2.0f * cam.zoom));
        const float wy = float(radarAlarm_.y) - (cam.y + float(viewH_) / (2.0f * cam.zoom));
        if (view3d()) {
            const float cyaw = std::cos(camYaw_), syaw = std::sin(camYaw_);
            dx = wx * cyaw + wy * syaw;
            dy = -wx * syaw + wy * cyaw;
        } else {
            dx = wx;
            dy = wy;
        }
    }
    const float len = std::hypot(dx, dy);
    if (len < 1.0f) return;
    dx /= len;
    dy /= len;

    const float pad = skin_ ? skin_->px(22.0f) : 24.0f;
    const float topPad = phone_ && hud_ ? hud_->barBottom() + pad : (command_ ? command_->topBarH() + pad : pad);
    const float minX = pad, maxX = std::max(minX + 1.0f, float(viewW_) - pad);
    const float minY = std::min(topPad, float(viewH_) * 0.4f), maxY = std::max(minY + 1.0f, float(viewH_) - pad);
    float t = 1e9f;
    if (dx > 1e-4f) t = std::min(t, (maxX - cx) / dx);
    else if (dx < -1e-4f) t = std::min(t, (minX - cx) / dx);
    if (dy > 1e-4f) t = std::min(t, (maxY - cy) / dy);
    else if (dy < -1e-4f) t = std::min(t, (minY - cy) / dy);
    if (!std::isfinite(t) || t <= 0.0f) return;

    const Uint64 ageMs = nowMs - radarAlarm_.lastHit;
    const float inT = std::clamp(float(ageMs) / 220.0f, 0.0f, 1.0f);
    const float entryPush = inT < 1.0f ? (std::exp(-inT * 6.0f) * std::cos(inT * 10.5f) * (skin_ ? skin_->px(14.0f) : 14.0f)) : 0.0f;
    const float ax = std::clamp(cx + dx * t + dx * entryPush, minX, maxX);
    const float ay = std::clamp(cy + dy * t + dy * entryPush, minY, maxY);
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.012f);
    const float fade = std::clamp(1.0f - float(ageMs) / 4500.0f, 0.25f, 1.0f);
    const float baseR = skin_ ? skin_->px(12.0f) : 14.0f;
    const SDL_FRect hitRc{ax - baseR * 1.4f, ay - baseR * 1.4f, baseR * 2.8f, baseR * 2.8f};
    const bool hot = mouseX_ >= hitRc.x && mouseY_ >= hitRc.y && mouseX_ < hitRc.x + hitRc.w && mouseY_ < hitRc.y + hitRc.h;
    const float r = baseR * (1.0f + 0.12f * pulse + (hot ? 0.14f : 0.0f));
    threatArrowRect_ = hitRc;

    const bool worm = radarAlarm_.kind == render::RadarAlarm::Kind::Worm;
    const bool special = radarAlarm_.kind == render::RadarAlarm::Kind::Special;
    const Uint8 cr = 255, cg = worm ? 174 : special ? 228 : 68, cb = worm ? 52 : special ? 84 : 46;
    const SDL_FColor fill{float(cr) / 255.0f, float(cg) / 255.0f, float(cb) / 255.0f, (0.72f + 0.25f * pulse) * fade};
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);

    // Expanding radar ping waves radiating from the off-screen directional indicator.
    for (int w = 0; w < 2; ++w) {
        const float phase = float((nowMs + Uint64(w) * 420) % 840) / 840.0f;
        const float ease = 1.0f - (1.0f - phase) * (1.0f - phase);
        const float ringR = r * (0.95f + 1.45f * ease);
        const Uint8 ringA = Uint8(std::clamp(int((1.0f - phase) * fade * (hot ? 235.0f : 185.0f)), 0, 235));
        if (ringA == 0) continue;
        SDL_FPoint ring[25];
        for (int i = 0; i <= 24; ++i) {
            const float a = float(i) * 6.2831853f / 24.0f;
            ring[i] = {ax + ringR * std::cos(a), ay + ringR * std::sin(a)};
        }
        SDL_SetRenderDrawColor(r_, cr, cg, cb, ringA);
        SDL_RenderLines(r_, ring, 25);
    }

    const float px = -dy, py = dx;
    const SDL_FPoint tip{ax + dx * r, ay + dy * r};
    const SDL_FPoint left{ax - dx * r * 0.7f + px * r * 0.75f, ay - dy * r * 0.7f + py * r * 0.75f};
    const SDL_FPoint right{ax - dx * r * 0.7f - px * r * 0.75f, ay - dy * r * 0.7f - py * r * 0.75f};
    SDL_Vertex v[3] = {{tip, fill, {0, 0}}, {left, fill, {0, 0}}, {right, fill, {0, 0}}};
    constexpr int idx[3] = {0, 1, 2};
    SDL_RenderGeometry(r_, nullptr, v, 3, idx, 3);
    const SDL_FPoint outline[4] = {tip, left, right, tip};
    SDL_SetRenderDrawColor(r_, 255, hot ? 255 : 240, hot ? 230 : 200, Uint8(std::clamp(int(fade * 245.0f), 0, 245)));
    SDL_RenderLines(r_, outline, 4);

    if (skin_) {
        const char* glyph = worm ? "W" : special ? "*" : "!";
        const float gts = skin_->ts() * 0.85f;
        const float gw = skin_->textW(glyph, gts, true), gh = skin_->textH(gts);
        const float gx = ax - dx * r * 0.16f - gw * 0.5f;
        const float gy = ay - dy * r * 0.16f - gh * 0.5f;
        skin_->label(glyph, gx, gy, render::Colour{255, 250, 235, Uint8(std::clamp(int(fade * 255.0f), 0, 255))}, gts, true);
    }
}

// Not original: each kill by one of the player's units or buildings (World::killEvents) pops a gold
// "+1" over the killer that rises and fades over ~1.3 s; kills by the same killer while its popup is
// up raise the count ("+2", a little pop). The popup follows the killer while it lives.
void Session::drawKillPopups(const game::World& world, const render::Camera& cam) {
    const Uint64 nowMs = SDL_GetTicks();
    const std::uint32_t tick = world.gameTicks();
    if (tick < lastKillTick_) lastKillTick_ = tick;  // (a load / restart)
    if (playerSide_ >= 0 && playerSide_ < int(world.sides().size())) {
        const auto& me = world.sides()[std::size_t(playerSide_)];
        for (const game::KillEvent& k : world.killEvents()) {
            if (k.tick <= lastKillTick_ || k.tick > tick || k.killerSide != playerSide_) continue;
            const int idx = k.killer;
            if (idx < 0 || idx >= int(me.links.size())) continue;
            const auto kind = me.links[std::size_t(idx)].kind;
            const bool building = kind == game::SlotKind::Building;
            if (!building && kind != game::SlotKind::Unit) continue;
            auto it = std::find_if(killPopups_.begin(), killPopups_.end(),
                                   [&](const KillPopup& p) { return p.idx == idx && p.building == building && nowMs - p.ms < 1000; });
            if (it != killPopups_.end()) {
                ++it->count;
                it->ms = nowMs;
                continue;
            }
            KillPopup p;
            p.idx = idx;
            p.building = building;
            p.ms = nowMs;
            if (building) {
                const auto& b = me.buildings[std::size_t(idx)];
                p.x = (b.tileX + b.maxX + 1) * 16.0f;
                p.y = b.tileY * 32.0f;
            } else {
                const auto& u = me.units[std::size_t(idx)];
                p.type = u.type;
                p.x = float(game::fixToPixel(u.posX));
                p.y = float(game::fixToPixel(u.posY));
            }
            if (killPopups_.size() >= 24) killPopups_.erase(killPopups_.begin());
            killPopups_.push_back(p);
        }
    }
    lastKillTick_ = tick;
    std::erase_if(killPopups_, [&](const KillPopup& p) { return nowMs - p.ms > 1300; });
    if (classicUi() || !skin_ || killPopups_.empty() || playerSide_ < 0 || playerSide_ >= int(world.sides().size())) return;
    const auto& me = world.sides()[std::size_t(playerSide_)];
    for (KillPopup& p : killPopups_) {
        if (!p.building && p.idx < int(me.units.size())) {  // follow the killer while it lives
            const auto& u = me.units[std::size_t(p.idx)];
            if (u.alive && u.state != game::UnitState::Dead && u.type == p.type && me.links[std::size_t(p.idx)].kind == game::SlotKind::Unit) {
                p.x = float(game::fixToPixel(u.posX));
                p.y = float(game::fixToPixel(u.posY));
            }
        }
        float sx = 0, sy = 0;
        if (view3d()) {
            if (!view3d()->worldToScreen(p.x, p.y, 18.0f, sx, sy) || !std::isfinite(sx) || !std::isfinite(sy)) continue;
        } else {
            sx = (p.x - cam.x) * cam.zoom;
            sy = (p.y - cam.y) * cam.zoom;
        }
        if (sx < -30 || sx > float(viewW_) + 30 || sy < -30 || sy > float(viewH_) + 30) continue;
        if (world.outsideSight(int(p.x) >> 5, int(p.y) >> 5)) continue;  // (cells)
        const float t = float(nowMs - p.ms) / 1300.0f;
        const float rise = skin_->px(6.0f) + skin_->px(16.0f) * (1.0f - (1.0f - t) * (1.0f - t));
        const float a = t < 0.65f ? 1.0f : std::clamp((1.0f - t) / 0.35f, 0.0f, 1.0f);
        const float pop = t < 0.12f ? 1.0f + 0.35f * (1.0f - t / 0.12f) : 1.0f;
        const std::string label = "+" + std::to_string(std::min(p.count, 99));
        const float ts = skin_->ts() * 1.05f * pop, tw = skin_->textW(label, ts, true), th = skin_->textH(ts);
        const float x = std::round(sx - tw * 0.5f), y = std::round(sy - skin_->px(14.0f) - rise - th);
        skin_->label(label, x + 1, y + 1, render::Colour{0, 0, 0, Uint8(std::clamp(int(a * 200.0f), 0, 255))}, ts, true);
        skin_->label(label, x, y, render::Colour{255, 214, 96, Uint8(std::clamp(int(a * 255.0f), 0, 255))}, ts, true);
    }
}

// Not original: a travelling worm (state 27) heads for its target cell; when one of the player's ground
// units stands within a cell of it and the worm is in sight (not shrouded, inside the dynamic fog), the
// sand under that unit trembles - jittering amber rings - and a "!" pulses over it, stronger and faster
// as the worm closes in (from 12 cells away). Nothing is read that the worm's own visible wake would
// not tell an attentive player; it only names the victim.
void Session::drawWormWarnings(const game::World& world, const render::Camera& cam) {
    if (classicUi() || !skin_ || playerSide_ < 0 || playerSide_ >= int(world.sides().size())) return;
    const auto& T = world.rules().templates->bin;
    const auto& me = world.sides()[std::size_t(playerSide_)];
    const Uint64 nowMs = SDL_GetTicks();
    for (int s = 0; s < int(world.sides().size()); ++s) {
        const auto& side = world.sides()[std::size_t(s)];
        for (int i = side.firstUnit; i >= 0; i = side.nextObject(i)) {
            const auto& w = side.units[std::size_t(i)];
            if (!w.alive || w.type < 0 || T.units[w.type].specialBehavior != game::behaviour::kSandworm) continue;
            if (w.state != game::UnitState::Wandering || (w.flags & game::unit_flags::kCloaked)) continue;  // (deep: no wake)
            // (Cell::shroud holds the viewer's plane while a frame is drawn: swapViewShroud)
            if (!world.inBounds(w.blockFromX, w.blockFromY) || (world.cell(w.blockFromX, w.blockFromY).shroud & 0xF) == 1 ||
                world.outsideSight(w.blockFromX, w.blockFromY))
                continue;
            const float wx = float(game::fixToPixel(w.posX)), wy = float(game::fixToPixel(w.posY));
            const float dist = std::hypot(float(w.targetX) * 32 + 16 - wx, float(w.targetY) * 32 + 16 - wy) / 32.0f;
            if (dist > 12.0f) continue;
            const float close = std::clamp(1.0f - dist / 12.0f, 0.0f, 1.0f);  // 0 far .. 1 at the maw
            for (int j = me.firstUnit; j >= 0; j = me.nextObject(j)) {
                const auto& u = me.units[std::size_t(j)];
                if (!u.alive || u.state == game::UnitState::Dead || (u.flags & 0x140) || T.units[u.type].isInfantry) continue;  // (worms swallow vehicles)
                if (std::abs(u.blockFromX - w.targetX) > 1 || std::abs(u.blockFromY - w.targetY) > 1) continue;
                const float ux = float(game::fixToPixel(u.posX)), uy = float(game::fixToPixel(u.posY));
                float sx = 0, sy = 0;
                if (view3d()) {
                    if (!view3d()->worldToScreen(ux, uy, 0.0f, sx, sy) || !std::isfinite(sx) || !std::isfinite(sy)) continue;
                } else {
                    sx = (ux - cam.x) * cam.zoom;
                    sy = (uy - cam.y) * cam.zoom;
                }
                if (sx < -40 || sx > float(viewW_) + 40 || sy < -40 || sy > float(viewH_) + 40) continue;
                const float scale = view3d() ? 1.0f : cam.zoom;
                const float freq = 0.010f + 0.018f * close;  // faster tremor as it nears
                SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
                for (int ring = 0; ring < 3; ++ring) {
                    const float ph = std::fmod(float(nowMs) * freq * 0.12f + ring / 3.0f, 1.0f);
                    const float rad = (8.0f + 14.0f * ph) * scale;
                    const Uint8 a = Uint8(std::clamp(int((1.0f - ph) * (90 + 150 * close)), 0, 255));
                    SDL_FPoint pts[33];
                    for (int k = 0; k <= 32; ++k) {
                        const float ang = float(k) * 6.2831853f / 32;
                        // the jitter: the ring's edge shakes like sand on a drum skin
                        const float jit = 1.0f + 0.12f * close * std::sin(ang * 7 + float(nowMs) * freq * 3.0f + ring);
                        pts[k] = {sx + std::cos(ang) * rad * jit, sy + std::sin(ang) * rad * 0.62f * jit};
                    }
                    SDL_SetRenderDrawColor(r_, 255, 176, 64, a);
                    SDL_RenderLines(r_, pts, 33);
                }
                const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * freq);
                const float ts = skin_->ts() * (1.0f + 0.25f * close * pulse), tw = skin_->textW("!", ts, true), th = skin_->textH(ts);
                const float shake = close * skin_->px(1.5f) * std::sin(float(nowMs) * 0.09f);
                const SDL_FRect badge{std::round(sx - tw * 0.5f - skin_->px(3) + shake), std::round(sy - skin_->px(22.0f) - th), std::round(tw + skin_->px(6)), std::round(th)};
                skin_->fill(badge, render::Colour{40, 20, 6, Uint8(160 + 80 * pulse)});
                skin_->outline(badge, render::Colour{255, 176, 64, Uint8(170 + 85 * pulse)}, std::max(1.0f, skin_->px(1.0f)));
                skin_->label("!", badge.x + skin_->px(3), badge.y, render::Colour{255, 214, 120, 255}, ts, true);
            }
        }
    }
}

// Veterancy (not original; game/veterancy.cpp): 1..3 gold chevrons over each ranked unit in sight
// (the elite's third one brighter), stacked above where the health bar sits. Cloaked enemies stay hidden.
void Session::drawVeteranChevrons(const game::World& world, const render::Camera& cam) {
    if (classicUi() || !skin_ || world.veterans().empty()) return;
    const auto& T = world.rules().templates->bin;
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
    for (const game::VetRecord& v : world.veterans()) {
        const int rank = world.vetRank(v.side, v.unit);
        if (rank <= 0) continue;
        const auto& u = world.sides()[std::size_t(v.side)].units[std::size_t(v.unit)];
        if (u.flags & 0x140) continue;  // (carried / hidden)
        if (v.side != playerSide_ && (u.flags & game::unit_flags::kCloaked)) continue;
        const int tx = game::fixToPixel(u.posX) >> 5, ty = game::fixToPixel(u.posY) >> 5;
        if (!world.inBounds(tx, ty) || world.outsideSight(tx, ty) ||
            (mapRenderer_->showShroud && (world.cell(tx, ty).shroud & 0xF) == 1))  // (the drawn plane: swapViewShroud)
            continue;
        const float ux = float(game::fixToPixel(u.posX)), uy = float(game::fixToPixel(u.posY));
        const float lift = T.units[u.type].isInfantry ? 14.0f : 20.0f;
        float sx = 0, sy = 0;
        if (view3d()) {
            if (!view3d()->worldToScreen(ux, uy, lift, sx, sy) || !std::isfinite(sx) || !std::isfinite(sy)) continue;
        } else {
            sx = (ux - cam.x) * cam.zoom;
            sy = (uy - lift - cam.y) * cam.zoom;
        }
        if (sx < -20 || sx > float(viewW_) + 20 || sy < -20 || sy > float(viewH_) + 20) continue;
        const float w = std::max(4.0f, skin_->px(4.0f)), h = std::max(2.0f, skin_->px(2.2f)), gap = std::max(2.0f, skin_->px(1.8f));
        for (int c = 0; c < rank; ++c) {
            const float y = sy - float(c) * gap;
            const bool elite = rank == 3 && c == 2;
            const render::Colour col = elite ? render::Colour{255, 240, 170, 255} : render::Colour{240, 190, 90, 255};
            for (int o = 0; o < 2; ++o) {  // a dark outline, then the chevron
                const float t = o == 0 ? 1.0f : 0.0f;
                if (o == 0) SDL_SetRenderDrawColor(r_, 20, 12, 4, 200);
                else SDL_SetRenderDrawColor(r_, col.r, col.g, col.b, col.a);
                SDL_RenderLine(r_, sx - w - t, y - h - t, sx, y + t);
                SDL_RenderLine(r_, sx, y + t, sx + w + t, y - h - t);
            }
        }
    }
}

// Not original (game/veterancy.cpp): when one of the player's units ranks up, a golden ring bursts out
// from it, a column of light flickers up and its new chevrons rise over it with the rank's name, all in
// ~1.4 s; the unit is followed while it lives.
void Session::drawPromotions(const game::World& world, const render::Camera& cam) {
    const Uint64 nowMs = SDL_GetTicks();
    const std::uint32_t tick = world.gameTicks();
    if (tick < lastPromotionTick_) lastPromotionTick_ = tick;
    for (const game::PromotionEvent& p : world.promotionEvents()) {
        if (p.tick <= lastPromotionTick_ || p.tick > tick || p.side != playerSide_) continue;
        if (promotions_.size() >= 12) promotions_.erase(promotions_.begin());
        const int ptype = p.unit >= 0 && p.unit < int(world.sides()[std::size_t(playerSide_)].units.size())
                              ? world.sides()[std::size_t(playerSide_)].units[std::size_t(p.unit)].type
                              : -1;
        promotions_.push_back({p.unit, p.rank, ptype, float(p.x), float(p.y), nowMs});
    }
    lastPromotionTick_ = tick;
    std::erase_if(promotions_, [&](const Promotion& p) { return nowMs - p.ms > 1400; });
    if (classicUi() || !skin_ || promotions_.empty() || playerSide_ < 0 || playerSide_ >= int(world.sides().size())) return;
    const auto& me = world.sides()[std::size_t(playerSide_)];
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
    for (Promotion& p : promotions_) {
        if (p.unit >= 0 && p.unit < int(me.units.size()) && me.links[std::size_t(p.unit)].kind == game::SlotKind::Unit) {
            const auto& u = me.units[std::size_t(p.unit)];
            if (u.alive && u.state != game::UnitState::Dead && u.type == p.type) {
                p.x = float(game::fixToPixel(u.posX));
                p.y = float(game::fixToPixel(u.posY));
            }
        }
        float sx = 0, sy = 0;
        if (view3d()) {
            if (!view3d()->worldToScreen(p.x, p.y, 8.0f, sx, sy) || !std::isfinite(sx) || !std::isfinite(sy)) continue;
        } else {
            sx = (p.x - cam.x) * cam.zoom;
            sy = (p.y - cam.y) * cam.zoom;
        }
        if (sx < -60 || sx > float(viewW_) + 60 || sy < -60 || sy > float(viewH_) + 60) continue;
        const float t = float(nowMs - p.ms) / 1400.0f;
        const float scale = view3d() ? 1.0f : cam.zoom;
        // 1. the burst ring (first 45 %)
        if (t < 0.45f) {
            const float e = t / 0.45f, ease = 1.0f - (1.0f - e) * (1.0f - e);
            const float rad = (6.0f + 22.0f * ease) * scale;
            SDL_FPoint ring[33];
            for (int k = 0; k <= 32; ++k) {
                const float a = float(k) * 6.2831853f / 32;
                ring[k] = {sx + std::cos(a) * rad, sy + std::sin(a) * rad * 0.6f};
            }
            SDL_SetRenderDrawColor(r_, 255, 226, 140, Uint8(std::clamp(int((1.0f - e) * 235.0f), 0, 255)));
            SDL_RenderLines(r_, ring, 33);
        }
        // 2. the light column (flickers, fades by 60 %)
        if (t < 0.6f) {
            const float a = (1.0f - t / 0.6f) * (0.75f + 0.25f * std::sin(float(nowMs) * 0.05f));
            const float hgt = 34.0f * scale, half = std::max(2.0f, 3.5f * scale);
            const SDL_FRect col{std::round(sx - half), std::round(sy - hgt), std::round(2 * half), std::round(hgt)};
            SDL_SetRenderDrawColor(r_, 255, 236, 170, Uint8(std::clamp(int(a * 120.0f), 0, 255)));
            SDL_RenderFillRect(r_, &col);
        }
        // 3. the chevrons and the rank's name rising and fading
        const float alpha = t < 0.7f ? 1.0f : std::clamp((1.0f - t) / 0.3f, 0.0f, 1.0f);
        const float rise = skin_->px(28.0f) * (1.0f - (1.0f - t) * (1.0f - t));
        const float cy = sy - skin_->px(24.0f) - rise;
        const float w = std::max(5.0f, skin_->px(5.0f)), h = std::max(3.0f, skin_->px(2.8f)), gap = std::max(3.0f, skin_->px(2.4f));
        for (int c = 0; c < p.rank; ++c) {
            const float y = cy - float(c) * gap;
            SDL_SetRenderDrawColor(r_, 255, 214, 96, Uint8(std::clamp(int(alpha * 255.0f), 0, 255)));
            for (int o = 0; o < 2; ++o) {  // a two-pixel stroke
                SDL_RenderLine(r_, sx - w, y - h + float(o), sx, y + float(o));
                SDL_RenderLine(r_, sx, y + float(o), sx + w, y - h + float(o));
            }
        }
        static const char* const kRanks[3] = {"Veteran", "Hardened", "Elite"};
        const std::string name = render::tr(kRanks[std::clamp(p.rank, 1, 3) - 1]);
        const float ts = skin_->ts() * 0.9f, tw = skin_->textW(name, ts, true);
        const float ly = cy - float(p.rank) * gap - skin_->textH(ts) - skin_->px(2.0f);
        skin_->label(name, std::round(sx - tw * 0.5f) + 1, std::round(ly) + 1, render::Colour{0, 0, 0, Uint8(std::clamp(int(alpha * 190.0f), 0, 255))}, ts, true);
        skin_->label(name, std::round(sx - tw * 0.5f), std::round(ly), render::Colour{255, 226, 140, Uint8(std::clamp(int(alpha * 255.0f), 0, 255))}, ts, true);
    }
}

void Session::drawStatusOverlays(const game::World& world, const render::Camera& cam) {
    if (classicUi() || !skin_ || playerSide_ < 0 || playerSide_ >= int(world.sides().size())) return;
    const Uint64 nowMs = SDL_GetTicks();
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.009f);
    const auto& me = world.sides()[std::size_t(playerSide_)];
    const auto& T = world.rules().templates->bin;
    const auto eco = world.economy(playerSide_);
    const bool lowPower = eco.powerPercent < 100;
    const auto bq = world.buildingQueue(playerSide_);
    const auto uqs = world.unitQueues(playerSide_);

    auto projectWorld = [&](float wx, float wy, float& sx, float& sy) {
        if (view3d()) return view3d()->worldToScreen(wx, wy, 10.0f, sx, sy) && std::isfinite(sx) && std::isfinite(sy);
        sx = (wx - cam.x) * cam.zoom;
        sy = (wy - cam.y) * cam.zoom;
        return true;
    };

    // Per-building status overlays: repairing wrench cross, unpowered turret warning, active factory progress bar.
    for (int i = me.firstBuilding; i >= 0; i = me.nextObject(i)) {
        const auto& b = me.buildings[std::size_t(i)];
        if (!b.alive || b.state == 17 || (b.flags & (game::building_flags::kBuildup | game::building_flags::kSelling | 0x100000)))
            continue;
        const auto& bt = T.buildings[b.type];
        const float cx = b.tileX * 32.0f + std::max(32.0f, float(bt.artWidth)) * 0.5f;
        const float cy = b.tileY * 32.0f + std::max(32.0f, float(bt.artHeight)) * 0.35f;
        float sx = 0, sy = 0;
        if (!projectWorld(cx, cy, sx, sy)) continue;
        if (sx < -40 || sx > float(viewW_) + 40 || sy < -40 || sy > float(viewH_) + 40) continue;

        if (b.flags & game::building_flags::kRepairing) {
            const float r = skin_->px(6.5f);
            const SDL_FRect pill{std::round(sx - r), std::round(sy - r), std::round(2 * r), std::round(2 * r)};
            skin_->fill(pill, render::Colour{16, 26, 14, Uint8(170 + 55 * pulse)});
            skin_->outline(pill, render::Colour{120, 245, 110, Uint8(160 + 85 * pulse)}, std::max(1.0f, skin_->px(1.0f)));
            const float arm = skin_->px(3.5f), th = std::max(2.0f, skin_->px(1.8f));
            skin_->fill({std::round(sx - arm), std::round(sy - th * 0.5f), std::round(2 * arm), std::round(th)},
                        render::Colour{150, 255, 130, 245});
            skin_->fill({std::round(sx - th * 0.5f), std::round(sy - arm), std::round(th), std::round(2 * arm)},
                        render::Colour{150, 255, 130, 245});
            // Rising green repair '+' sparks drifting above the repairing structure.
            const Uint64 rNow = SDL_GetTicks();
            for (int sp = 0; sp < 3; ++sp) {
                const float ph = std::fmod(float(rNow) * 0.00095f + float(sp) * 0.333f + float(i) * 0.17f, 1.0f);
                const float ox = std::sin(ph * 6.2831853f + float(sp) * 2.1f) * skin_->px(10.0f) + float(sp - 1) * skin_->px(5.0f);
                const float oy = -skin_->px(6.0f + 16.0f * ph);
                const Uint8 sa = Uint8(std::clamp(int(std::sin(ph * 3.14159265f) * 230.0f), 0, 230));
                const float saArm = skin_->px(2.4f);
                const float px = std::round(sx + ox), py = std::round(sy + oy);
                skin_->fill({px - saArm, py, std::round(2.0f * saArm), 1.0f}, render::Colour{140, 255, 135, sa});
                skin_->fill({px, py - saArm, 1.0f, std::round(2.0f * saArm)}, render::Colour{140, 255, 135, sa});
            }
        } else if (lowPower && bt.actLikeTurret && bt.requireEnoughPower) {
            const float ts = skin_->ts() * 0.95f;
            const char* mark = "!";
            const float tw = skin_->textW(mark, ts, true), th = skin_->textH(ts);
            const float bw = std::max(th, tw + skin_->px(6));
            const SDL_FRect badge{std::round(sx - bw * 0.5f), std::round(sy - th * 0.5f), std::round(bw), std::round(th)};
            skin_->fill(badge, render::Colour{52, 16, 10, Uint8(180 + 60 * pulse)});
            skin_->outline(badge, render::Colour{255, 110, 68, Uint8(150 + 100 * pulse)}, std::max(1.0f, skin_->px(1.0f)));
            skin_->label(mark, badge.x + (bw - tw) * 0.5f, badge.y, render::Colour{255, 210, 120, 255}, ts, true);
        }

        // Critical Construction Yard alert (< 35% HP): pulsing crimson-amber corner brackets around all 4 yard corners.
        if (bt.specialBehavior == game::building_behaviour::kConstructionYard && bt.hitPoints > 0 && b.health > 0 &&
            std::int64_t(b.health) * 100 < std::int64_t(bt.hitPoints) * 35) {
            const float critP = 0.5f + 0.5f * std::sin(float(SDL_GetTicks()) * 0.014f);
            const float bw = std::max(32.0f, float(bt.artWidth));
            const float bh = std::max(32.0f, float(bt.artHeight));
            const float wx0 = b.tileX * 32.0f, wy0 = b.tileY * 32.0f;
            const SDL_FPoint corners[4] = {{wx0, wy0}, {wx0 + bw, wy0}, {wx0 + bw, wy0 + bh}, {wx0, wy0 + bh}};
            float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
            bool allOk = true;
            for (const auto& pt : corners) {
                float px = 0.0f, py = 0.0f;
                if (!projectWorld(pt.x, pt.y, px, py)) { allOk = false; break; }
                minX = std::min(minX, px); maxX = std::max(maxX, px);
                minY = std::min(minY, py); maxY = std::max(maxY, py);
            }
            if (allOk && maxX > minX && maxY > minY) {
                minX -= skin_->px(3.0f * critP); maxX += skin_->px(3.0f * critP);
                minY -= skin_->px(3.0f * critP); maxY += skin_->px(3.0f * critP);
                const float arm = std::clamp((maxX - minX) * 0.24f, skin_->px(6.0f), skin_->px(18.0f));
                const float thick = std::max(2.0f, skin_->px(2.0f));
                const render::Colour col{255, Uint8(64 + 76 * critP), 48, Uint8(std::clamp(int(145.0f + 110.0f * critP), 0, 255))};
                const float xs[2] = {minX, maxX}, ys[2] = {minY, maxY};
                for (float ex : xs)
                    for (float ey : ys) {
                        const float dx = ex == minX ? arm : -arm;
                        const float dy = ey == minY ? arm : -arm;
                        skin_->fill({std::min(ex, ex + dx), ey - thick * 0.5f, std::abs(dx), thick}, col);
                        skin_->fill({ex - thick * 0.5f, std::min(ey, ey + dy), thick, std::abs(dy)}, col);
                    }
            }
        }

        // Starport approach beacons: light only the primary starport receiving the inbound frigate.
        if (bt.specialBehavior == game::building_behaviour::kStarport && world.starportBusy(playerSide_) &&
            i == me.primaryBuilding[7]) {
            const Uint64 spNow = SDL_GetTicks();
            const float bw = std::max(32.0f, float(bt.artWidth));
            const float bh = std::max(32.0f, float(bt.artHeight));
            const float bx0 = b.tileX * 32.0f + bw * 0.14f, bx1 = b.tileX * 32.0f + bw * 0.86f;
            const float by0 = b.tileY * 32.0f + bh * 0.16f, by1 = b.tileY * 32.0f + bh * 0.84f;
            const SDL_FPoint corners[4] = {{bx0, by0}, {bx1, by0}, {bx1, by1}, {bx0, by1}};
            const float dotR = std::max(2.0f, skin_->px(2.4f));
            for (int c = 0; c < 4; ++c) {
                float csx = 0.0f, csy = 0.0f;
                if (!projectWorld(corners[c].x, corners[c].y, csx, csy)) continue;
                const float ph = 0.5f + 0.5f * std::sin(float(spNow) * 0.01f - float(c) * 1.5707963f);
                const float haloR = dotR * (1.5f + 0.7f * ph);
                skin_->fill({std::round(csx - haloR), std::round(csy - haloR), std::round(2 * haloR), std::round(2 * haloR)},
                            render::Colour{255, 175, 48, Uint8(std::clamp(int(45.0f + 95.0f * ph), 0, 140))});
                skin_->fill({std::round(csx - dotR), std::round(csy - dotR), std::round(2 * dotR), std::round(2 * dotR)},
                            render::Colour{255, Uint8(210 + 40 * ph), Uint8(110 + 95 * ph), Uint8(std::clamp(int(145.0f + 110.0f * ph), 0, 255))});
            }
        }

        // Selected refinery: draw animated amber links to own live harvesters.
        if (b.selected && bt.specialBehavior == game::building_behaviour::kRefinery) {
            const float clipMaxX = float(viewW_) + 24.0f, clipMaxY = float(viewH_) + 24.0f;
            auto clipSeg = [&](float x0, float y0, float x1, float y1, float& t0, float& t1) {
                const float dx = x1 - x0, dy = y1 - y0;
                t0 = 0.0f; t1 = 1.0f;
                auto edge = [&](float p, float q) {
                    if (p == 0.0f) return q >= 0.0f;
                    const float u = q / p;
                    if (p < 0.0f) { if (u > t1) return false; if (u > t0) t0 = u; }
                    else { if (u < t0) return false; if (u < t1) t1 = u; }
                    return true;
                };
                return edge(-dx, x0 + 24.0f) && edge(dx, clipMaxX - x0) && edge(-dy, y0 + 24.0f) && edge(dy, clipMaxY - y0);
            };
            SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
            for (int ui = me.firstUnit; ui >= 0; ui = me.nextObject(ui)) {
                const auto& u = me.units[std::size_t(ui)];
                if (!u.alive || u.state == game::UnitState::Dead || (u.flags & game::unit_flags::kExcluded)) continue;
                if (T.units[u.type].specialBehavior != game::behaviour::kHarvester) continue;
                float hx = 0, hy = 0;
                if (!projectWorld(float(game::fixToPixel(u.posX)), float(game::fixToPixel(u.posY)), hx, hy)) continue;
                const float dx = sx - hx, dy = sy - hy;
                const float dist = std::hypot(dx, dy);
                if (dist < 16.0f) continue;
                float ct0 = 0.0f, ct1 = 1.0f;
                if (!clipSeg(hx, hy, sx, sy, ct0, ct1) || ct1 <= ct0) continue;
                const bool assignedHere = (u.refineryIndex == b.index);
                const bool returning = assignedHere &&
                                       (u.state == game::UnitState::MovingToRefinery || u.state == game::UnitState::EnteringRefinery ||
                                        u.state == game::UnitState::UnloadingSpice || u.byte29 >= 7);
                const Uint8 alpha = returning ? Uint8(165 + 55 * pulse) : 115;
                SDL_SetRenderDrawColor(r_, 255, returning ? 205 : 175, returning ? 95 : 65, alpha);
                const float ux = dx / dist, uy = dy / dist;
                const float dash = 9.0f, period = 16.0f;
                const float phase = std::fmod(float(nowMs) * (returning ? 0.06f : 0.03f), period);
                const float visStart = ct0 * dist, visEnd = ct1 * dist;
                const float baseD = phase + std::floor((visStart - phase) / period) * period;
                const int maxSteps = std::min(1024, int(std::ceil((visEnd - baseD) / period)) + 1);
                for (int step = 0; step < maxSteps; ++step) {
                    const float d = baseD + float(step) * period;
                    if (d >= visEnd) break;
                    const float d0 = std::max(visStart, d), d1 = std::min(visEnd, d + dash);
                    if (d1 > d0) SDL_RenderLine(r_, hx + ux * d0, hy + uy * d0, hx + ux * d1, hy + uy * d1);
                }
            }
        }

        // Slim production progress bar on the active primary factory / construction yard,
        // plus a brief house-accent hatch flash on confirmed production completion.
        if (b.flags & 0x80) {
            const Uint64 fNow = SDL_GetTicks();
            if (factoryTrackSide_ != playerSide_) {
                factoryTrackSide_ = playerSide_;
                prevYardReady_ = bq.active && bq.ready;
                lastFactorySpawnTick_ = world.gameTicks();
                factoryFlashes_.clear();
            }
            float prog = -1.0f;
            bool completedNow = false;
            if (bt.specialBehavior == game::building_behaviour::kConstructionYard) {
                const bool yardReady = bq.active && bq.ready;
                if (yardReady && !prevYardReady_) completedNow = true;
                prevYardReady_ = yardReady;
                if (bq.active && !bq.ready) prog = bq.fraction;
            } else {
                for (const auto& q : uqs) {
                    if (!q.active || q.ready) continue;
                    const auto& ut = T.units[q.type];
                    if (ut.prereq1BuildingGroup == bt.buildingGroup) {
                        prog = q.fraction;
                        break;
                    }
                }
                // Confirmed unit rollout: a newly born unit leaving a building of this factory's group.
                for (int ui = me.firstUnit; ui >= 0; ui = me.nextObject(ui)) {
                    const auto& u = me.units[std::size_t(ui)];
                    if (!u.alive || u.bornTick <= lastFactorySpawnTick_) continue;
                    if (T.units[u.type].prereq1BuildingGroup != bt.buildingGroup) continue;
                    if (u.state == game::UnitState::LeavingBuilding) {
                        completedNow = true;
                        break;
                    }
                }
            }
            auto fp = std::find_if(factoryFlashes_.begin(), factoryFlashes_.end(),
                                   [i](const FactoryFlash& f) { return f.index == i; });
            if (completedNow) {
                if (fp == factoryFlashes_.end()) {
                    factoryFlashes_.push_back({i, fNow});
                    fp = std::prev(factoryFlashes_.end());
                } else {
                    fp->flashMs = fNow;
                }
            }
            const float bw = skin_->px(28.0f), bh = std::max(2.0f, skin_->px(2.5f));
            const SDL_FRect bar{std::round(sx - bw * 0.5f), std::round(sy + skin_->px(10.0f)), std::round(bw), std::round(bh)};
            const render::Colour ac = skin_->accent();
            if (prog >= 0.0f) {
                skin_->fill({bar.x - 1, bar.y - 1, bar.w + 2, bar.h + 2}, render::Colour{0, 0, 0, 175});
                skin_->fill({bar.x, bar.y, std::round(bar.w * std::clamp(prog, 0.0f, 1.0f)), bar.h},
                            render::Colour{ac.r, ac.g, ac.b, 235});
            }
            if (fp != factoryFlashes_.end() && fp->flashMs > 0 && fNow >= fp->flashMs && fNow - fp->flashMs < 360) {
                const float u = float(fNow - fp->flashMs) / 360.0f;
                const float fade = (1.0f - u) * (1.0f - u);
                const float ex = u * skin_->px(5.0f);
                const SDL_FRect ring{bar.x - ex, bar.y - ex * 0.5f, bar.w + 2.0f * ex, bar.h + ex};
                skin_->fill(bar, render::Colour{255, 244, 195, Uint8(std::clamp(int(fade * 195.0f), 0, 195))});
                skin_->outline(ring, render::Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(fade * 245.0f), 0, 245))},
                               std::max(1.0f, skin_->px(1.3f)));
            }
        }
    }

    // Observe confirmed building sales (World::freeBuilding pays the refund when a selling building leaves the map).
    if (sellingTrackSide_ != playerSide_) {
        sellingTrackSide_ = playerSide_;
        sellingTracked_.clear();
        sellPopups_.clear();
    }
    for (int i = me.firstBuilding; i >= 0; i = me.nextObject(i)) {
        const auto& b = me.buildings[std::size_t(i)];
        if (!b.alive || !(b.flags & (game::building_flags::kSelling | game::building_flags::kSold))) continue;
        const bool already = std::any_of(sellingTracked_.begin(), sellingTracked_.end(), [&](const SellingTrack& t) {
            return t.index == i && t.tileX == b.tileX && t.tileY == b.tileY && t.type == b.type;
        });
        if (already) continue;
        std::uint32_t v = world.buildingCost(b.type, 0, playerSide_);
        if (T.buildings[b.type].specialBehavior == game::building_behaviour::kRefinery) {
            const int harvType = T.groupIds[game::group_ids::kHarvester];
            const std::uint32_t hc = world.unitCost(harvType, playerSide_);
            v = v > hc ? v - hc : 0;
        }
        const int refund = int(v >> 1);
        if (refund <= 0) continue;
        const auto& bt = T.buildings[b.type];
        const float cx = b.tileX * 32.0f + std::max(32.0f, float(bt.artWidth)) * 0.5f;
        const float cy = b.tileY * 32.0f + std::max(32.0f, float(bt.artHeight)) * 0.35f;
        sellingTracked_.push_back({i, b.tileX, b.tileY, b.type, cx, cy, refund});
    }
    for (auto it = sellingTracked_.begin(); it != sellingTracked_.end();) {
        const bool stillPresent = it->index >= 0 && it->index < int(me.buildings.size()) &&
                                  me.buildings[std::size_t(it->index)].alive &&
                                  me.buildings[std::size_t(it->index)].tileX == it->tileX &&
                                  me.buildings[std::size_t(it->index)].tileY == it->tileY &&
                                  me.buildings[std::size_t(it->index)].type == it->type;
        if (!stillPresent) {
            if (sellPopups_.size() >= 8) sellPopups_.erase(sellPopups_.begin());
            sellPopups_.push_back({it->wx, it->wy, it->refund, SDL_GetTicks()});
            it = sellingTracked_.erase(it);
        } else {
            ++it;
        }
    }

    if (factoryTrackSide_ == playerSide_) lastFactorySpawnTick_ = world.gameTicks();

    // Observe confirmed building upgrades across the full building-group range to spawn battlefield rings + banners.
    // (Engineer captures are enqueued directly with their exact building coordinates in playSoundEvents().)
    const Uint64 banNow = SDL_GetTicks();
    if (bannerTrackSide_ != playerSide_) {
        bannerTrackSide_ = playerSide_;
        lastUpgrades_.fill(0);
        for (std::size_t g = 0; g < lastUpgrades_.size() && g < me.upgrades.size(); ++g) lastUpgrades_[g] = me.upgrades[g];
        lastPrimaryBySlot_ = me.primaryBuilding;
        buildingBanners_.clear();
    } else {
        for (std::size_t g = 0; g < lastUpgrades_.size() && g < me.upgrades.size(); ++g) {
            if (me.upgrades[g] > lastUpgrades_[g]) {
                int spawned = 0;
                for (int i = me.firstBuilding; i >= 0 && spawned < 4; i = me.nextObject(i)) {
                    const auto& b = me.buildings[std::size_t(i)];
                    if (!b.alive || T.buildings[b.type].buildingGroup != int(g)) continue;
                    const auto& bt = T.buildings[b.type];
                    const float cx = b.tileX * 32.0f + std::max(32.0f, float(bt.artWidth)) * 0.5f;
                    const float cy = b.tileY * 32.0f + std::max(32.0f, float(bt.artHeight)) * 0.35f;
                    if (buildingBanners_.size() >= 8) buildingBanners_.erase(buildingBanners_.begin());
                    buildingBanners_.push_back({cx, cy, render::tr("UPGRADED"), true, banNow});
                    ++spawned;
                }
            }
            lastUpgrades_[g] = me.upgrades[g];
        }
        for (std::size_t slot = 0; slot < me.primaryBuilding.size(); ++slot) {
            const int prevIdx = lastPrimaryBySlot_[slot];
            const int curIdx = me.primaryBuilding[slot];
            if (curIdx >= 0 && curIdx < int(me.buildings.size()) && me.buildings[std::size_t(curIdx)].alive &&
                prevIdx >= 0 && curIdx != prevIdx) {
                const auto& b = me.buildings[std::size_t(curIdx)];
                const auto& bt = T.buildings[b.type];
                const float cx = b.tileX * 32.0f + std::max(32.0f, float(bt.artWidth)) * 0.5f;
                const float cy = b.tileY * 32.0f + std::max(32.0f, float(bt.artHeight)) * 0.35f;
                if (buildingBanners_.size() >= 8) buildingBanners_.erase(buildingBanners_.begin());
                buildingBanners_.push_back({cx, cy, render::tr("PRIMARY"), true, banNow});
            }
            lastPrimaryBySlot_[slot] = curIdx;
        }
    }
    if (!buildingBanners_.empty()) {
        constexpr Uint64 kBannerLife = 1500;
        buildingBanners_.erase(
            std::remove_if(buildingBanners_.begin(), buildingBanners_.end(),
                           [banNow](const BuildingBanner& b) { return banNow < b.sinceMs || banNow - b.sinceMs >= kBannerLife; }),
            buildingBanners_.end());
        const render::Colour ac = skin_->accent();
        for (const auto& bb : buildingBanners_) {
            float sx = 0.0f, sy = 0.0f;
            if (!projectWorld(bb.wx, bb.wy, sx, sy)) continue;
            const float u = float(banNow - bb.sinceMs) / float(kBannerLife);
            const float ease = 1.0f - (1.0f - u) * (1.0f - u);
            const float fade = u < 0.14f ? (u / 0.14f) : (1.0f - (u - 0.14f) / 0.86f);
            // Expanding house-accent / gold ring on the ground for the first 650 ms.
            if (u < 0.45f) {
                const float ru = u / 0.45f;
                const float rease = 1.0f - (1.0f - ru) * (1.0f - ru);
                const float rx = (18.0f + 44.0f * rease) * (view3d() ? ppp_ : cam.zoom);
                const float ry = rx * 0.72f;
                SDL_FPoint ring[25];
                for (int ri = 0; ri <= 24; ++ri) {
                    const float a = float(ri) * 6.2831853f / 24.0f;
                    ring[ri] = {sx + rx * std::cos(a), sy + ry * std::sin(a)};
                }
                SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
                const render::Colour rc = bb.isUpgrade ? render::Colour{255, 224, 115, 255} : ac;
                SDL_SetRenderDrawColor(r_, rc.r, rc.g, rc.b, Uint8(std::clamp(int((1.0f - ru) * 245.0f), 0, 245)));
                SDL_RenderLines(r_, ring, 25);
            }
            const Uint8 a = Uint8(std::clamp(int(fade * 255.0f), 0, 255));
            const float ts = skin_->ts() * 1.08f;
            const float tw = skin_->textW(bb.text, ts, true), th = skin_->textH(ts);
            const float pad = skin_->px(5.0f);
            const float py = sy - skin_->px(12.0f + 26.0f * ease);
            const SDL_FRect box{std::round(sx - tw * 0.5f - pad), std::round(py - th * 0.5f - pad * 0.45f),
                                std::round(tw + 2.0f * pad), std::round(th + pad * 0.9f)};
            const render::Colour rim = bb.isUpgrade ? render::Colour{255, 220, 105, a} : render::Colour{ac.r, ac.g, ac.b, a};
            skin_->fill(box, render::Colour{18, 14, 10, Uint8(std::clamp(int(fade * 215.0f), 0, 215))});
            skin_->outline(box, rim, std::max(1.0f, skin_->px(1.2f)));
            skin_->label(bb.text, box.x + pad, box.y + pad * 0.45f,
                         render::Colour{255, 242, 195, a}, ts, true);
        }
    }

    // Devastator self-destruct countdown: accelerating crimson world-space blast-radius ring derived from warhead rules.
    {
        const float maxDelay = std::max(1.0f, float(world.rules().vars ? world.rules().vars->devastatorExplodeDelay : 40));
        float blastRadius = 96.0f;
        const int selfDestructWeapon = static_cast<std::uint8_t>(T.groupIds[51]);
        if (world.rules().armour && selfDestructWeapon < formats::kMaxWeapons) {
            const int wh = T.weapons[selfDestructWeapon].warhead;
            if (wh >= 0 && wh < formats::kOrigWarheads && world.rules().armour->warheads[wh].radius > 0)
                blastRadius = float(world.rules().armour->warheads[wh].radius);
        }
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        for (int si = 0; si < int(world.sides().size()); ++si) {
            const auto& sd = world.sides()[std::size_t(si)];
            for (int ui = sd.firstUnit; ui >= 0; ui = sd.nextObject(ui)) {
                const auto& u = sd.units[std::size_t(ui)];
                if (!u.alive || u.state != game::UnitState::Selfdestruct || (u.flags & game::unit_flags::kExcluded)) continue;
                if (render::cloakedFrom(u, world.viewSide())) continue;
                const float wx = float(game::fixToPixel(u.posX)), wy = float(game::fixToPixel(u.posY));
                const int tx = int(wx) >> 5, ty = int(wy) >> 5;
                if (!world.inBounds(tx, ty) || world.outsideSight(tx, ty) ||
                    (mapRenderer_->showShroud && (world.shroudOf(world.viewSide(), tx, ty) & 0xF) == 1))
                    continue;
                const float prog = std::clamp(1.0f - float(u.byte29) / maxDelay, 0.0f, 1.0f);
                // Continuous accelerating pulse phase derived solely from countdown progress (uptime-independent).
                const float phase = (4.0f * prog + 12.0f * prog * prog) * 6.2831853f;
                const float dp = 0.5f + 0.5f * std::sin(phase);
                const float outerRad = blastRadius * (0.95f + 0.06f * dp);
                const float innerRad = blastRadius * std::max(0.15f, 1.0f - prog);
                auto drawGroundCircle = [&](float rad, render::Colour col) {
                    constexpr int kSeg = 32;
                    SDL_FPoint pts[kSeg + 1];
                    int n = 0;
                    auto flush = [&] {
                        if (n > 1) {
                            SDL_SetRenderDrawColor(r_, col.r, col.g, col.b, col.a);
                            SDL_RenderLines(r_, pts, n);
                        }
                        n = 0;
                    };
                    for (int k = 0; k <= kSeg; ++k) {
                        const float a = float(k) * 6.2831853f / float(kSeg);
                        float px = 0.0f, py = 0.0f;
                        if (!projectWorld(wx + rad * std::cos(a), wy + rad * std::sin(a), px, py)) { flush(); continue; }
                        pts[n++] = {px, py};
                    }
                    flush();
                };
                drawGroundCircle(outerRad, render::Colour{255, Uint8(55 + 65 * dp), 42, Uint8(std::clamp(int(145.0f + 105.0f * dp), 0, 250))});
                drawGroundCircle(innerRad, render::Colour{255, 200, 110, Uint8(std::clamp(int(120.0f + 125.0f * prog), 0, 245))});
            }
        }
    }

    // Trembling sandy-amber seismic ground rings at visible Wormsign / WormAttack locations (~1.5 s).
    if (!wormSeismics_.empty()) {
        const Uint64 wNow = SDL_GetTicks();
        constexpr Uint64 kSeismicLife = 1500;
        wormSeismics_.erase(
            std::remove_if(wormSeismics_.begin(), wormSeismics_.end(),
                           [wNow, this](const WormSeismic& s) {
                               return s.side != playerSide_ || wNow < s.sinceMs || wNow - s.sinceMs >= kSeismicLife;
                           }),
            wormSeismics_.end());
        const float scale = view3d() ? ppp_ : cam.zoom;
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        for (const auto& ws : wormSeismics_) {
            const int tx = int(ws.wx) >> 5, ty = int(ws.wy) >> 5;
            if (!world.inBounds(tx, ty) || world.outsideSight(tx, ty) ||
                (mapRenderer_->showShroud && (world.shroudOf(world.viewSide(), tx, ty) & 0xF) == 1))
                continue;
            float sx = 0.0f, sy = 0.0f;
            if (!projectWorld(ws.wx, ws.wy, sx, sy)) continue;
            const float u = float(wNow - ws.sinceMs) / float(kSeismicLife);
            const float overallFade = 1.0f - u;
            for (int w = 0; w < 3; ++w) {
                const float start = float(w) * 0.22f;
                if (u < start) continue;
                const float wu = std::clamp((u - start) / (1.0f - start), 0.0f, 1.0f);
                const float ease = 1.0f - (1.0f - wu) * (1.0f - wu);
                const float baseR = (14.0f + 56.0f * ease) * scale;
                const Uint8 a = Uint8(std::clamp(int((1.0f - wu) * overallFade * 235.0f), 0, 235));
                if (a == 0) continue;
                SDL_FPoint ring[29];
                for (int ri = 0; ri <= 28; ++ri) {
                    const float ang = float(ri) * 6.2831853f / 28.0f;
                    // Subtle seismic tremor along the ring perimeter.
                    const float jitter = std::sin(ang * 7.0f + float(wNow) * 0.025f + float(w) * 1.9f) * 2.4f * scale * (1.0f - wu);
                    const float rr = baseR + jitter;
                    ring[ri] = {sx + rr * std::cos(ang), sy + rr * 0.68f * std::sin(ang)};
                }
                SDL_SetRenderDrawColor(r_, 255, Uint8(186 - 30 * w), 78, a);
                SDL_RenderLines(r_, ring, 29);
            }
        }
    }

    // Floating amber +$... refund popups rising from sold buildings.
    if (!sellPopups_.empty()) {
        const Uint64 sNow = SDL_GetTicks();
        constexpr Uint64 kSellLife = 1150;
        sellPopups_.erase(
            std::remove_if(sellPopups_.begin(), sellPopups_.end(),
                           [sNow](const SellPopup& p) { return sNow < p.sinceMs || sNow - p.sinceMs >= kSellLife; }),
            sellPopups_.end());
        for (const auto& sp : sellPopups_) {
            float sx = 0.0f, sy = 0.0f;
            if (!projectWorld(sp.wx, sp.wy, sx, sy)) continue;
            const float u = float(sNow - sp.sinceMs) / float(kSellLife);
            const float ease = 1.0f - (1.0f - u) * (1.0f - u);
            const float fade = u < 0.15f ? (u / 0.15f) : (1.0f - (u - 0.15f) / 0.85f);
            const float pop = u < 0.2f ? std::sin((u / 0.2f) * 3.14159265f) : 0.0f;
            const Uint8 a = Uint8(std::clamp(int(fade * 255.0f), 0, 255));
            const std::string txt = "+$" + std::to_string(sp.refund);
            const float ts = skin_->ts() * (1.05f + 0.15f * pop);
            const float tw = skin_->textW(txt, ts, true), th = skin_->textH(ts);
            const float pad = skin_->px(4.0f);
            const float py = sy - skin_->px(10.0f + 26.0f * ease);
            const SDL_FRect box{std::round(sx - tw * 0.5f - pad), std::round(py - th * 0.5f - pad * 0.5f),
                                std::round(tw + 2.0f * pad), std::round(th + pad)};
            skin_->fill(box, render::Colour{24, 18, 10, Uint8(std::clamp(int(fade * 210.0f), 0, 210))});
            skin_->outline(box, render::Colour{255, 200, 82, a}, std::max(1.0f, skin_->px(1.0f)));
            skin_->label(txt, box.x + pad, box.y + pad * 0.5f, render::Colour{155, 250, 130, a}, ts, true);
        }
    }

    // Sell mode: show exact +$XXX refund pill next to the cursor when hovering an own sellable building.
    if (cursorMode_ == 3 && mouseX_ >= 0 && mouseX_ < viewW_ && mouseY_ >= 0 && mouseY_ < viewH_ && !overUi(mouseX_, mouseY_)) {
        float wx = 0, wy = 0;
        screenToWorld(mouseX_, mouseY_, wx, wy, true);
        const int tx = int(std::floor(wx / 32.0f)), ty = int(std::floor(wy / 32.0f));
        int bs = -1, bi = -1;
        if (const game::Building* b = world.buildingAt(tx, ty, bs, bi);
            b && bs == playerSide_ && !(b->flags & (game::building_flags::kBuildup | game::building_flags::kSelling | game::building_flags::kSold))) {
            std::uint32_t v = world.buildingCost(b->type, 0, bs);
            if (T.buildings[b->type].specialBehavior == game::building_behaviour::kRefinery) {
                const int harvType = T.groupIds[game::group_ids::kHarvester];
                const std::uint32_t hc = world.unitCost(harvType, bs);
                v = v > hc ? v - hc : 0;
            }
            const int refund = int(v >> 1);
            if (refund > 0) {
                const std::string tag = "+$" + std::to_string(refund);
                const float ts = skin_->ts() * 1.05f;
                const float tw = skin_->textW(tag, ts, true), th = skin_->textH(ts);
                const float pad = skin_->px(4.0f);
                const float px = std::clamp(mouseX_ + skin_->px(12.0f), 4.0f, std::max(4.0f, float(viewW_) - tw - 2 * pad - 4.0f));
                const float py = std::max(4.0f, mouseY_ - th - 2 * pad - skin_->px(8.0f));
                const SDL_FRect box{std::round(px), std::round(py), std::round(tw + 2 * pad), std::round(th + 2 * pad)};
                skin_->fill(box, render::Colour{24, 18, 10, 232});
                skin_->outline(box, render::UiSkin::kGold, std::max(1.0f, skin_->px(1.0f)));
                skin_->label(tag, box.x + pad, box.y + pad, render::UiSkin::kGood, ts, true);
            }
        }
    }

    // Repair mode: show HP % and exact estimated repair cost (or Repairing status) when hovering an own repairable building.
    if (cursorMode_ == 2 && mouseX_ >= 0 && mouseX_ < viewW_ && mouseY_ >= 0 && mouseY_ < viewH_ && !overUi(mouseX_, mouseY_)) {
        float wx = 0, wy = 0;
        screenToWorld(mouseX_, mouseY_, wx, wy, true);
        const int tx = int(std::floor(wx / 32.0f)), ty = int(std::floor(wy / 32.0f));
        int bs = -1, bi = -1;
        if (const game::Building* b = world.buildingAt(tx, ty, bs, bi);
            b && bs == playerSide_ && !(b->flags & (game::building_flags::kBuildup | game::building_flags::kSelling | game::building_flags::kSold))) {
            const auto& bt = T.buildings[b->type];
            if ((bt.flags & game::building_flags::kSelectable) && bt.hitPoints > 0 && b->health < int(bt.hitPoints)) {
                const int hpPct = std::clamp(int(std::int64_t(std::max(0, int(b->health))) * 100 / bt.hitPoints), 0, 99);
                const std::uint32_t v = std::max<std::uint32_t>(1u, world.rules().vars->buildingRepairValue);
                const std::uint32_t cost = world.buildingCost(b->type, 0, bs);
                const std::uint32_t perStep = std::max<std::uint32_t>(1u, ((cost * v) >> 1) / bt.hitPoints);
                const std::uint32_t missing = std::uint32_t(int(bt.hitPoints) - std::max(0, int(b->health)));
                const std::uint32_t steps = (missing + v - 1u) / v;
                const std::uint32_t totalCost = steps * perStep;
                const bool active = (b->flags & game::building_flags::kRepairing) != 0;
                const std::string tag = active ? render::trf("Repairing %d%%", hpPct)
                                               : ("HP " + std::to_string(hpPct) + "%  (-$" + std::to_string(totalCost) + ")");
                const float ts = skin_->ts() * 1.0f;
                const float tw = skin_->textW(tag, ts, true), th = skin_->textH(ts);
                const float pad = skin_->px(4.0f);
                const float px = std::clamp(mouseX_ + skin_->px(12.0f), 4.0f, std::max(4.0f, float(viewW_) - tw - 2 * pad - 4.0f));
                const float py = std::max(4.0f, mouseY_ - th - 2 * pad - skin_->px(8.0f));
                const SDL_FRect box{std::round(px), std::round(py), std::round(tw + 2 * pad), std::round(th + 2 * pad)};
                skin_->fill(box, render::Colour{18, 24, 14, 232});
                skin_->outline(box, active ? render::UiSkin::kGood : render::UiSkin::kWarn, std::max(1.0f, skin_->px(1.0f)));
                skin_->label(tag, box.x + pad, box.y + pad, active ? render::UiSkin::kGood : render::UiSkin::kSand, ts, true);
            }
        }
    }
}

void Session::drawIdleHarvesterBadge(const game::World& world) {
    idleHarvRect_ = {};
    if (classicUi() || phone_ || replay_ || paused_ || !skin_ || playerSide_ < 0 || playerSide_ >= int(world.sides().size()))
        return;
    const auto& me = world.sides()[std::size_t(playerSide_)];
    const auto& T = world.rules().templates->bin;
    int idleCount = 0;
    for (int i = me.firstUnit; i >= 0; i = me.nextObject(i)) {
        const auto& u = me.units[std::size_t(i)];
        if (!u.alive || u.state != game::UnitState::Idle || (u.flags & game::unit_flags::kExcluded)) continue;
        if (T.units[u.type].specialBehavior == game::behaviour::kHarvester) ++idleCount;
    }
    if (idleCount == 0) { lastIdleHarvCount_ = 0; return; }
    const Uint64 nowMs = SDL_GetTicks();
    if (idleCount > lastIdleHarvCount_) idleHarvPopMs_ = nowMs;
    lastIdleHarvCount_ = idleCount;
    const float pop = (idleHarvPopMs_ > 0 && nowMs >= idleHarvPopMs_ && nowMs - idleHarvPopMs_ < 260)
                          ? std::sin((float(nowMs - idleHarvPopMs_) / 260.0f) * 3.14159265f)
                          : 0.0f;

    const std::string label = render::trf("IDLE HARV: %d", idleCount);
    const float ts = skin_->ts() * 0.92f;
    const float tw = skin_->textW(label, ts, true), th = skin_->textH(ts);
    const float padX = skin_->px(6.0f);
    const float extra = pop * skin_->px(2.0f);
    const SDL_FRect rc{std::round(skin_->px(79.0f) - extra), std::round(skin_->px(3.0f) - extra * 0.5f),
                       std::round(tw + 2 * padX + 2 * extra), std::round(skin_->px(17.0f) + extra)};
    idleHarvRect_ = rc;
    const bool hot = mouseX_ >= rc.x && mouseY_ >= rc.y && mouseX_ < rc.x + rc.w && mouseY_ < rc.y + rc.h;
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.008f);
    skin_->fill(rc, hot ? render::Colour{64, 42, 16, 240} : render::Colour{34, 22, 12, 225});
    skin_->outline(rc, render::Colour{255, Uint8(192 + 50 * pop), Uint8(72 + 90 * pop), Uint8(std::min(255, int(130 + 120 * pulse + 90 * pop)))},
                   std::max(1.0f, skin_->px(1.1f + 0.5f * pop)));
    skin_->label(label, rc.x + padX + extra, rc.y + (rc.h - th) * 0.5f,
                 hot ? render::Colour{255, 242, 195, 255} : render::UiSkin::kWarn, ts, true);
}

void Session::drawSpecialStatusPill(const game::World& world) {
    specialPillRect_ = {};
    specialPillBeh_ = -1;
    specialPillReady_ = false;
    specialPillStarport_ = false;
    if (classicUi() || phone_ || replay_ || paused_ || !skin_ || !sidebar_ || playerSide_ < 0 || playerSide_ >= int(world.sides().size()))
        return;

    const auto& T = world.rules().templates->bin;
    std::string label;
    float progress = -1.0f;
    for (const auto& q : world.unitQueues(playerSide_)) {
        if (!q.active) continue;
        const int beh = T.units[q.type].specialBehavior;
        if (beh != game::behaviour::kSaboteur && beh != game::behaviour::kFremen &&
            beh != game::behaviour::kOrnithopter && beh != game::behaviour::kDeathHand)
            continue;
        specialPillBeh_ = beh;
        specialPillReady_ = q.ready;
        progress = q.fraction;
        const std::string name = sidebar_->unitName(world, q.type);
        label = q.ready ? (name + ": " + render::tr("READY"))
                        : (name + " " + std::to_string(std::clamp(int(q.fraction * 100.0f), 0, 99)) + "%");
        if (q.ready) break;
    }
    if (label.empty() && world.starportBusy(playerSide_)) {
        specialPillStarport_ = true;
        label = render::tr("FRIGATE ON ITS WAY");
    }
    const Uint64 nowMs = SDL_GetTicks();
    if (specialPillReady_ && !prevSpecialReady_) {
        specialReadyMs_ = nowMs;
        specialReadyBanner_ = label;
    }
    prevSpecialReady_ = specialPillReady_;
    if (label.empty()) return;

    const float ts = skin_->ts() * 0.9f;
    const float tw = skin_->textW(label, ts, true), th = skin_->textH(ts);
    const float padX = skin_->px(6.0f);
    const float x0 = idleHarvRect_.w > 0 ? (idleHarvRect_.x + idleHarvRect_.w + skin_->px(5.0f)) : skin_->px(79.0f);
    const float pillW = std::round(tw + 2 * padX);
    if (x0 + pillW > float(viewW_) - skin_->px(200.0f)) return;  // avoid colliding with top-right readouts on narrow windows
    const SDL_FRect rc{std::round(x0), std::round(skin_->px(3.0f)), pillW, std::round(skin_->px(17.0f))};
    specialPillRect_ = rc;

    const bool hot = mouseX_ >= rc.x && mouseY_ >= rc.y && mouseX_ < rc.x + rc.w && mouseY_ < rc.y + rc.h;
    const bool nearReady = !specialPillReady_ && progress >= 0.85f;
    const float nearFrac = nearReady ? std::clamp((progress - 0.85f) / 0.15f, 0.0f, 1.0f) : 0.0f;
    const float pulseFreq = nearReady ? (0.01f + 0.02f * nearFrac) : 0.01f;
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * pulseFreq);
    skin_->fill(rc, hot ? render::Colour{52, 38, 18, 240} : render::Colour{28, 20, 13, 225});
    if (progress >= 0.0f && !specialPillReady_) {
        const float bh = std::max(2.0f, skin_->px(2.0f));
        const render::Colour ac = skin_->accent();
        skin_->fill({rc.x + 1, rc.y + rc.h - bh - 1, std::round((rc.w - 2) * std::clamp(progress, 0.0f, 1.0f)), bh},
                    render::Colour{ac.r, ac.g, ac.b, 220});
    }
    const render::Colour ac = skin_->accent();
    const render::Colour rim = specialPillReady_ ? render::Colour{110, 245, 110, Uint8(150 + 105 * pulse)}
                             : nearReady ? render::Colour{ac.r, ac.g, ac.b, Uint8(120 + 135 * pulse)}
                             : specialPillStarport_ ? render::Colour{255, 195, 72, Uint8(130 + 95 * pulse)}
                                                    : render::Colour{170, 135, 82, 200};
    skin_->outline(rc, rim, std::max(1.0f, skin_->px(nearReady ? 1.4f : 1.1f)));
    if (specialPillReady_ && specialReadyMs_ > 0 && nowMs >= specialReadyMs_ && nowMs - specialReadyMs_ < 650) {
        const float u = float(nowMs - specialReadyMs_) / 650.0f;
        const float expand = u * skin_->px(6.0f);
        const SDL_FRect ring{rc.x - expand, rc.y - expand, rc.w + 2.0f * expand, rc.h + 2.0f * expand};
        skin_->outline(ring, render::Colour{140, 255, 140, Uint8(std::clamp(int((1.0f - u) * 235.0f), 0, 235))},
                       std::max(1.0f, skin_->px(1.5f)));
    }
    const render::Colour txtCol = specialPillReady_ ? render::UiSkin::kGood
                                : specialPillStarport_ ? render::UiSkin::kWarn
                                                       : render::UiSkin::kSand;
    skin_->label(label, rc.x + padX, rc.y + (rc.h - th) * 0.5f, txtCol, ts, true);

    // Brief house-colored readiness banner near top-center when a superweapon hits 100%.
    if (!specialReadyBanner_.empty() && specialReadyMs_ > 0 && nowMs >= specialReadyMs_ && nowMs - specialReadyMs_ < 2200) {
        const float elapsed = float(nowMs - specialReadyMs_);
        const float in = std::clamp(elapsed / 220.0f, 0.0f, 1.0f);
        const float out = elapsed > 1650.0f ? std::clamp((2200.0f - elapsed) / 550.0f, 0.0f, 1.0f) : 1.0f;
        const float a = in * out;
        const float bts = skin_->ts() * 1.15f;
        const float btw = skin_->textW(specialReadyBanner_, bts, true), bth = skin_->textH(bts);
        const float bw = std::round(btw + skin_->px(28.0f)), bh = std::round(bth + skin_->px(10.0f));
        const float slideY = (1.0f - (1.0f - (1.0f - in) * (1.0f - in))) * skin_->px(12.0f);
        const SDL_FRect brc{std::round((float(viewW_) - bw) * 0.5f),
                            std::round((command_ ? command_->topBarH() : skin_->px(22.0f)) + skin_->px(10.0f) - slideY),
                            bw, bh};
        skin_->fill(brc, render::Colour{16, 13, 10, Uint8(std::clamp(int(a * 215.0f), 0, 215))});
        skin_->fill({brc.x, brc.y, brc.w, std::max(2.0f, skin_->px(2.0f))},
                    render::Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(a * 255.0f), 0, 255))});
        skin_->outline(brc, render::Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(a * 230.0f), 0, 230))},
                       std::max(1.0f, skin_->px(1.2f)));
        skin_->label(specialReadyBanner_, brc.x + (brc.w - btw) * 0.5f, brc.y + (brc.h - bth) * 0.5f,
                     render::Colour{255, 240, 200, Uint8(std::clamp(int(a * 255.0f), 0, 255))}, bts, true);
    }
}

void Session::drawIdleArmyBadge(const game::World& world) {
    idleArmyRect_ = {};
    if (classicUi() || phone_ || replay_ || paused_ || !skin_ || playerSide_ < 0 || playerSide_ >= int(world.sides().size()))
        return;
    const auto& me = world.sides()[std::size_t(playerSide_)];
    const auto& T = world.rules().templates->bin;
    int idleCount = 0;
    for (int i = me.firstUnit; i >= 0; i = me.nextObject(i)) {
        const auto& u = me.units[std::size_t(i)];
        if (!u.alive || u.state != game::UnitState::Idle || (u.flags & game::unit_flags::kExcluded)) continue;
        const auto& ut = T.units[u.type];
        if (ut.primaryWeapon >= 0 && ut.specialBehavior != game::behaviour::kHarvester &&
            ut.specialBehavior != game::behaviour::kMcv && ut.specialBehavior != game::behaviour::kCarryall &&
            ut.specialBehavior != game::behaviour::kEngineer && ut.specialBehavior != game::behaviour::kSaboteur &&
            ut.specialBehavior != game::behaviour::kFrigate && ut.specialBehavior != game::behaviour::kOrnithopter &&
            ut.specialBehavior != game::behaviour::kDeathHand)
            ++idleCount;
    }
    if (idleCount == 0) { lastIdleArmyCount_ = 0; return; }
    const Uint64 nowMs = SDL_GetTicks();
    if (idleCount > lastIdleArmyCount_) idleArmyPopMs_ = nowMs;
    lastIdleArmyCount_ = idleCount;
    const float pop = (idleArmyPopMs_ > 0 && nowMs >= idleArmyPopMs_ && nowMs - idleArmyPopMs_ < 260)
                          ? std::sin((float(nowMs - idleArmyPopMs_) / 260.0f) * 3.14159265f)
                          : 0.0f;

    const std::string label = render::trf("IDLE UNITS: %d", idleCount);
    const float ts = skin_->ts() * 0.9f;
    const float tw = skin_->textW(label, ts, true), th = skin_->textH(ts);
    const float padX = skin_->px(6.0f);
    float x0 = skin_->px(79.0f);
    if (idleHarvRect_.w > 0) x0 = std::max(x0, idleHarvRect_.x + idleHarvRect_.w + skin_->px(5.0f));
    if (specialPillRect_.w > 0) x0 = std::max(x0, specialPillRect_.x + specialPillRect_.w + skin_->px(5.0f));
    const float pillW = std::round(tw + 2 * padX);
    if (x0 + pillW > float(viewW_) - skin_->px(200.0f)) return;
    const float extra = pop * skin_->px(2.0f);
    const SDL_FRect rc{std::round(x0 - extra), std::round(skin_->px(3.0f) - extra * 0.5f),
                       std::round(pillW + 2 * extra), std::round(skin_->px(17.0f) + extra)};
    idleArmyRect_ = rc;
    const bool hot = mouseX_ >= rc.x && mouseY_ >= rc.y && mouseX_ < rc.x + rc.w && mouseY_ < rc.y + rc.h;
    skin_->fill(rc, hot ? render::Colour{48, 36, 22, 238} : render::Colour{26, 20, 14, 215});
    const render::Colour ac = skin_->accent();
    skin_->outline(rc, (hot || pop > 0.2f) ? render::UiSkin::kGold : render::Colour{ac.r, ac.g, ac.b, 190},
                   std::max(1.0f, skin_->px(1.0f + 0.5f * pop)));
    skin_->label(label, rc.x + padX + extra, rc.y + (rc.h - th) * 0.5f, hot ? render::UiSkin::kGold : render::UiSkin::kSand, ts, true);
}

// Alert history (not original; render/alert_log.hpp): the latest located alerts stacked at the
// battlefield's right edge under the top bar, newest first; a click moves the camera there. Only
// with a working radar, as the radar's own alarm mark and the last-alarm key.
int Session::alertRowAt(float x, float y) const {
    for (int i = 0; i < alertRowN_; ++i) {
        const SDL_FRect& r = alertRows_[std::size_t(i)];
        if (x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h) return i;
    }
    return -1;
}

void Session::drawAlertLog() {
    alertRowN_ = 0;
    const Uint64 nowMs = SDL_GetTicks();
    alertLog_.expire(nowMs);
    if (classicUi() || phone_ || replay_ || paused_ || !skin_ || !command_ || !radarOn() || alertLog_.n == 0) return;
    const float ts = skin_->ts() * 0.85f, th = skin_->textH(ts);
    const float padX = skin_->px(5.0f), rowH = std::round(th + skin_->px(4.0f)), gap = skin_->px(2.0f);
    const float dot = std::round(th * 0.55f);
    float y = std::round(command_->topBarH() + skin_->px(6.0f));
    for (int i = 0; i < alertLog_.n; ++i) {
        const auto& a = alertLog_.e[std::size_t(i)];
        const float alpha = render::AlertLog::alpha(a, nowMs);
        if (alpha <= 0.0f) continue;
        const char* what = "Base under attack";
        render::Colour dc{255, 88, 52, 255};
        switch (a.kind) {
        case render::AlertLog::Kind::BaseAttack: break;
        case render::AlertLog::Kind::HarvesterAttack: what = "Harvester under attack"; dc = {255, 150, 60, 255}; break;
        case render::AlertLog::Kind::BuildingLost: what = "Building lost"; dc = {200, 60, 60, 255}; break;
        case render::AlertLog::Kind::Worm: what = "Worm sighted"; dc = {255, 196, 70, 255}; break;
        }
        const std::string baseLabel = render::tr(what);
        const std::string countText = a.count > 1 ? ("x" + std::to_string(std::min(a.count, 99))) : std::string{};
        const int secs = int((nowMs >= a.firstMs ? nowMs - a.firstMs : 0) / 1000);
        const std::string age = secs < 60 ? render::trf("%d s", secs) : render::trf("%d min", secs / 60);
        const float lw = skin_->textW(baseLabel, ts, true), aw = skin_->textW(age, ts, false);
        const float cw = countText.empty() ? 0.0f : (skin_->textW(countText, ts * 0.9f, true) + skin_->px(8.0f));
        const float accentW = std::max(2.0f, std::round(skin_->px(2.5f)));
        const float w = std::round(accentW + padX + dot + padX + lw + (cw > 0.0f ? skin_->px(4.0f) + cw : 0.0f) + padX * 2 + aw + padX);
        // Overshoot spring slide-in from the right over ~260 ms.
        const Uint64 sinceLast = nowMs >= a.lastMs ? nowMs - a.lastMs : 0;
        const float inT = std::clamp(float(sinceLast) / 260.0f, 0.0f, 1.0f);
        const float spring = inT < 1.0f ? (std::exp(-inT * 6.5f) * std::cos(inT * 11.0f)) : 0.0f;
        const float slide = spring * skin_->px(20.0f);
        const SDL_FRect rc{std::round(float(viewW_) - w - skin_->px(6.0f) + slide), y, w, rowH};
        const bool hot = mouseX_ >= rc.x && mouseY_ >= rc.y && mouseX_ < rc.x + rc.w && mouseY_ < rc.y + rc.h;
        const auto A = [alpha](int v) { return Uint8(std::clamp(int(float(v) * alpha), 0, 255)); };
        skin_->fill(rc, hot ? render::Colour{48, 36, 22, A(238)} : render::Colour{24, 18, 12, A(205)});
        // Left threat-accent bar + brief entry/refresh flash.
        const float flash = sinceLast < 420 ? (1.0f - float(sinceLast) / 420.0f) : 0.0f;
        skin_->fill({rc.x, rc.y, accentW, rc.h}, render::Colour{dc.r, dc.g, dc.b, A(int(210 + 45 * flash))});
        if (flash > 0.0f) {
            skin_->fill(rc, render::Colour{dc.r, dc.g, dc.b, A(int(flash * 52.0f))});
            skin_->outline(rc, render::Colour{dc.r, dc.g, dc.b, A(int(flash * 230.0f))}, std::max(1.0f, skin_->px(1.2f)));
        } else if (hot) {
            skin_->outline(rc, render::Colour{240, 190, 100, A(255)}, std::max(1.0f, skin_->px(1.0f)));
        }
        // Bottom lifetime decay bar showing remaining kShowMs duration.
        const float lifeFrac = std::clamp(1.0f - float(sinceLast) / float(render::AlertLog::kShowMs), 0.0f, 1.0f);
        const float barH = std::max(1.0f, std::round(skin_->px(1.5f)));
        skin_->fill({rc.x + accentW, rc.y + rc.h - barH, std::round((rc.w - accentW) * lifeFrac), barH},
                    render::Colour{dc.r, dc.g, dc.b, A(145)});
        // The kind's dot pulses while the alert is fresh (first 4 s after its last repeat).
        const float fresh = std::clamp(1.0f - float(sinceLast) / 4000.0f, 0.0f, 1.0f);
        const float pulse = fresh * (0.5f + 0.5f * std::sin(float(nowMs) * 0.012f));
        const SDL_FRect d{rc.x + accentW + padX, rc.y + std::round((rowH - dot) * 0.5f), dot, dot};
        skin_->fill(d, render::Colour{dc.r, dc.g, dc.b, A(int(170 + 85 * pulse))});
        const render::Colour text = hot ? render::UiSkin::kGold : render::UiSkin::kSand;
        skin_->label(baseLabel, d.x + dot + padX, rc.y + (rowH - th) * 0.5f, render::Colour{text.r, text.g, text.b, A(255)}, ts, true);
        if (!countText.empty()) {
            const float pop = sinceLast < 260 ? std::sin((float(sinceLast) / 260.0f) * 3.14159265f) : 0.0f;
            const float cts = ts * 0.9f;
            const float cth = skin_->textH(cts), ctw = skin_->textW(countText, cts, true);
            const float extra = pop * skin_->px(1.6f);
            const SDL_FRect pill{std::round(d.x + dot + padX + lw + skin_->px(4.0f) - extra),
                                 std::round(rc.y + (rowH - cth) * 0.5f - skin_->px(1.0f) - extra),
                                 std::round(ctw + skin_->px(6.0f) + 2.0f * extra),
                                 std::round(cth + skin_->px(2.0f) + 2.0f * extra)};
            skin_->fill(pill, render::Colour{dc.r, dc.g, dc.b, A(int(120 + 115 * pop))});
            skin_->outline(pill, render::Colour{255, 232, 180, A(int(130 + 125 * pop))}, std::max(1.0f, skin_->px(0.8f)));
            skin_->label(countText, pill.x + (pill.w - ctw) * 0.5f, pill.y + (pill.h - cth) * 0.5f,
                         render::Colour{255, 248, 230, A(255)}, cts, true);
        }
        skin_->label(age, rc.x + rc.w - padX - aw, rc.y + (rowH - th) * 0.5f, render::Colour{190, 170, 140, A(230)}, ts, false);
        alertRows_[std::size_t(alertRowN_)] = rc;
        alertRowRef_[std::size_t(alertRowN_)] = i;
        ++alertRowN_;
        y += rowH + gap;
    }
}

void Session::drawToast() {
    if (classicUi() || !skin_ || toastText_.empty()) return;
    const Uint64 nowMs = SDL_GetTicks();
    if (nowMs < toastSinceMs_ || nowMs >= toastUntilMs_) {
        toastText_.clear();
        return;
    }
    const float inT = std::clamp(float(nowMs - toastSinceMs_) / 120.0f, 0.0f, 1.0f);
    const float outT = std::clamp(float(toastUntilMs_ - nowMs) / 300.0f, 0.0f, 1.0f);
    const float a = std::min(inT, outT);
    const float ts = skin_->ts() * 1.05f;
    const float tw = skin_->textW(toastText_, ts, true), th = skin_->textH(ts);
    const float padX = skin_->px(10.0f), padY = skin_->px(4.0f);
    const float yBase = (phone_ && hud_ ? hud_->barBottom() : (command_ ? command_->topBarH() : 0.0f)) + skin_->px(10.0f);
    const float slide = (1.0f - inT) * skin_->px(6.0f);
    const float cx = phone_ ? (safe_.x + safe_.w * 0.5f) : (float(viewW_) * 0.5f);
    const SDL_FRect box{std::round(cx - (tw + 2 * padX) * 0.5f), std::round(yBase - slide),
                        std::round(tw + 2 * padX), std::round(th + 2 * padY)};
    skin_->fill(box, render::Colour{24, 17, 11, Uint8(std::clamp(int(a * 225.0f), 0, 225))});
    const render::Colour ac = skin_->accent();
    skin_->fill({box.x, box.y, box.w, std::max(2.0f, skin_->px(2.0f))},
                render::Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(a * 245.0f), 0, 245))});
    skin_->outline(box, render::Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(a * 220.0f), 0, 220))},
                   std::max(1.0f, skin_->px(1.0f)));
    skin_->label(toastText_, box.x + padX, box.y + padY,
                 render::Colour{255, 232, 175, Uint8(std::clamp(int(a * 255.0f), 0, 255))}, ts, true);
}

// Build plans (not original; game/build_plans.cpp): the player's planned buildings as pale blue
// footprints with a slow breathing outline, the next one to be placed a little brighter.
void Session::drawBuildPlans(const game::World& world) {
    if (classicUi() || world.buildPlans().empty()) return;
    const Uint64 nowMs = SDL_GetTicks();
    const float camX = cam_.x, camY = cam_.y;
    const float breathe = 0.5f + 0.5f * std::sin(float(nowMs) * 0.004f);
    bool first = true;
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
    for (const game::BuildPlan& p : world.buildPlans()) {
        if (p.side != playerSide_ || p.type < 0) continue;
        const auto& pt = data_->templates.bin.buildings[p.type];
        const std::uint32_t mask =
            pt.specialBehavior == game::building_behaviour::kConcrete ? pt.tilesOccupiedSolid : pt.tilesOccupiedAll;
        const float k = first ? 1.0f : 0.7f;
        first = false;
        for (int i = 0; i < 16; ++i) {
            if (!((mask >> i) & 1)) continue;
            const float tx = (p.x + i % 4) * 32.0f, ty = (std::max(1, p.y) + i / 4) * 32.0f;
            if (view3d()) {
                view3d()->fillGroundRect(tx, ty, tx + 32, ty + 32, SDL_FColor{0.35f, 0.7f, 1.0f, (0.16f + 0.08f * breathe) * k},
                                         SDL_FColor{0.75f, 0.9f, 1.0f, (0.35f + 0.3f * breathe) * k});
                continue;
            }
            const SDL_FRect rc{std::round((tx - camX) * cam_.zoom), std::round((ty - camY) * cam_.zoom), 32 * cam_.zoom, 32 * cam_.zoom};
            if (rc.x > viewW_ || rc.y > viewH_ || rc.x + rc.w < 0 || rc.y + rc.h < 0) continue;
            SDL_SetRenderDrawColor(r_, 90, 170, 255, Uint8((40 + 24 * breathe) * k));
            SDL_RenderFillRect(r_, &rc);
            SDL_SetRenderDrawColor(r_, 190, 225, 255, Uint8((90 + 80 * breathe) * k));
            SDL_RenderRect(r_, &rc);
        }
    }
}

void Session::drawPlacement(const game::World& world) {
    const Uint64 nowMs = SDL_GetTicks();
    const float camX = classicUi() ? std::floor(cam_.x) : cam_.x, camY = classicUi() ? std::floor(cam_.y) : cam_.y;
    // Brief settle flash (~320 ms) over the footprint after a successful placement (Enhanced / 3D).
    if (!classicUi() && placementFlash_.mask != 0 && nowMs >= placementFlash_.sinceMs) {
        const float elapsed = float(nowMs - placementFlash_.sinceMs);
        if (elapsed < 320.0f) {
            const float u = elapsed / 320.0f;
            const float a = (1.0f - u) * (1.0f - u);
            const float expand = u * 4.0f;
            int minX = 16, minY = 16, maxX = -1, maxY = -1;
            for (int i = 0; i < 16; ++i) {
                if (!((placementFlash_.mask >> i) & 1)) continue;
                const int cx = i % 4, cy = i / 4;
                minX = std::min(minX, cx); minY = std::min(minY, cy);
                maxX = std::max(maxX, cx); maxY = std::max(maxY, cy);
                const float tx = (placementFlash_.tx + cx) * 32.0f;
                const float ty = (placementFlash_.ty + cy) * 32.0f;
                if (view3d()) {
                    view3d()->fillGroundRect(tx - expand, ty - expand, tx + 32 + expand, ty + 32 + expand,
                                             SDL_FColor{0.55f, 1.0f, 0.62f, 0.32f * a},
                                             SDL_FColor{0.9f, 1.0f, 0.78f, 0.85f * a});
                } else {
                    const float ex = expand * cam_.zoom;
                    const SDL_FRect rc{std::round((tx - camX) * cam_.zoom - ex), std::round((ty - camY) * cam_.zoom - ex),
                                       32 * cam_.zoom + 2 * ex, 32 * cam_.zoom + 2 * ex};
                    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
                    SDL_SetRenderDrawColor(r_, 140, 255, 160, Uint8(std::clamp(int(a * 95.0f), 0, 95)));
                    SDL_RenderFillRect(r_, &rc);
                    SDL_SetRenderDrawColor(r_, 230, 255, 200, Uint8(std::clamp(int(a * 220.0f), 0, 220)));
                    SDL_RenderRect(r_, &rc);
                }
            }
            // Outer perimeter shockwave expanding smoothly from the placed footprint.
            if (maxX >= minX && maxY >= minY) {
                const float ease = 1.0f - (1.0f - u) * (1.0f - u);
                const float shock = ease * 10.0f;
                const float x0 = (placementFlash_.tx + minX) * 32.0f - shock;
                const float y0 = (placementFlash_.ty + minY) * 32.0f - shock;
                const float x1 = (placementFlash_.tx + maxX + 1) * 32.0f + shock;
                const float y1 = (placementFlash_.ty + maxY + 1) * 32.0f + shock;
                if (view3d()) {
                    view3d()->fillGroundRect(x0, y0, x1, y1, SDL_FColor{1.0f, 0.94f, 0.72f, 0.0f},
                                             SDL_FColor{1.0f, 0.95f, 0.72f, 0.9f * a});
                } else {
                    const SDL_FRect orc{std::round((x0 - camX) * cam_.zoom), std::round((y0 - camY) * cam_.zoom),
                                        std::round((x1 - x0) * cam_.zoom), std::round((y1 - y0) * cam_.zoom)};
                    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
                    SDL_SetRenderDrawColor(r_, 255, 242, 184, Uint8(std::clamp(int(a * 230.0f), 0, 230)));
                    SDL_RenderRect(r_, &orc);
                }
            }
        } else {
            placementFlash_.mask = 0;
        }
    }
    // Cascading domino stamp along a newly laid wall line (Enhanced / 3D).
    if (!classicUi() && !wallStamps_.empty()) {
        constexpr Uint64 kStampLife = 260;
        wallStamps_.erase(
            std::remove_if(wallStamps_.begin(), wallStamps_.end(),
                           [nowMs](const WallStamp& s) { return nowMs >= s.sinceMs && nowMs - s.sinceMs >= kStampLife; }),
            wallStamps_.end());
        for (const auto& s : wallStamps_) {
            if (nowMs < s.sinceMs) continue;
            const float u = float(nowMs - s.sinceMs) / float(kStampLife);
            const float a = (1.0f - u) * (1.0f - u);
            const float exp = (1.0f - (1.0f - u) * (1.0f - u)) * 5.0f;
            const float tx = s.tx * 32.0f, ty = s.ty * 32.0f;
            if (view3d()) {
                const SDL_FColor fc = s.placedNow ? SDL_FColor{0.45f, 1.0f, 0.55f, 0.35f * a}
                                                  : SDL_FColor{0.55f, 0.82f, 1.0f, 0.30f * a};
                view3d()->fillGroundRect(tx - exp, ty - exp, tx + 32 + exp, ty + 32 + exp, fc,
                                         SDL_FColor{0.95f, 0.98f, 1.0f, 0.85f * a});
            } else {
                const float ex = exp * cam_.zoom;
                const SDL_FRect rc{std::round((tx - camX) * cam_.zoom - ex), std::round((ty - camY) * cam_.zoom - ex),
                                   32 * cam_.zoom + 2 * ex, 32 * cam_.zoom + 2 * ex};
                SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
                if (s.placedNow) SDL_SetRenderDrawColor(r_, 120, 255, 145, Uint8(std::clamp(int(a * 110.0f), 0, 110)));
                else SDL_SetRenderDrawColor(r_, 140, 210, 255, Uint8(std::clamp(int(a * 95.0f), 0, 95)));
                SDL_RenderFillRect(r_, &rc);
                SDL_SetRenderDrawColor(r_, 240, 248, 255, Uint8(std::clamp(int(a * 225.0f), 0, 225)));
                SDL_RenderRect(r_, &rc);
            }
        }
    }
    if (placingType_ < 0) wallDrag_ = false;
    if (placingType_ < 0 || mouseX_ >= viewW_ || mouseY_ < 0) return;
    const GameData& g = *data_;
    const auto [px, py] = placementTile(mouseX_, mouseY_);
    if (wallDrag_) {  // wall lines (not original): the first cell that fits now green, the rest planned (blue)
        bool first = true;
        int n = 0;
        for (const auto& [cx, cy] : wallLine(px, py)) {
            const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.01f - float(n) * 0.55f);
            const bool now = first && world.canPlaceBuilding(playerSide_, placingType_, cx, cy);
            if (now) first = false;
            ++n;
            const float tx = cx * 32.0f, ty = std::max(1, cy) * 32.0f;
            if (view3d()) {
                view3d()->fillGroundRect(tx, ty, tx + 32, ty + 32,
                                         now ? SDL_FColor{0.24f, 0.86f, 0.35f, 0.3f + 0.14f * pulse} : SDL_FColor{0.35f, 0.7f, 1.0f, 0.22f + 0.1f * pulse},
                                         SDL_FColor{1, 1, 1, 0.4f + 0.2f * pulse});
                continue;
            }
            const SDL_FRect rc{std::round((tx - camX) * cam_.zoom), std::round((ty - camY) * cam_.zoom), 32 * cam_.zoom, 32 * cam_.zoom};
            if (now) SDL_SetRenderDrawColor(r_, 60, 220, 90, Uint8(80 + 36 * pulse));
            else SDL_SetRenderDrawColor(r_, 90, 170, 255, Uint8(60 + 30 * pulse));
            SDL_RenderFillRect(r_, &rc);
            SDL_SetRenderDrawColor(r_, 255, 255, 255, Uint8(110 + 60 * pulse));
            SDL_RenderRect(r_, &rc);
        }
        if (skin_ && n > 1) {
            const std::string tag = render::trf("Wall line: %d segments", n);
            const float pad = skin_->px(3), w = skin_->textW(tag) + 2 * pad, h = skin_->lineH() + 2 * pad;
            const float x = std::clamp(mouseX_ + skin_->px(14), 0.f, std::max(0.f, float(viewW_) - w));
            const float y = std::clamp(mouseY_ + skin_->px(14), 0.f, std::max(0.f, float(viewH_) - h));
            skin_->fill({x, y, w, h}, render::Colour{14, 26, 44, 225});
            skin_->label(tag, x + pad, y + pad, render::Colour{200, 230, 255, 255});
        }
        return;
    }
    std::array<bool, 16> ok{};
    const bool valid = world.canPlaceBuilding(playerSide_, placingType_, px, py, &ok);
    // Concrete slabs lay their tilesOccupiedSolid cells (2x2 / 3x3); the generic
    // footprint mask is a single tile for them (0x428ca0 passes template +0x594 for both).
    const auto& pt = g.templates.bin.buildings[placingType_];
    const std::uint32_t mask =
        pt.specialBehavior == game::building_behaviour::kConcrete ? pt.tilesOccupiedSolid : pt.tilesOccupiedAll;
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.008f);
    for (int i = 0; i < 16; ++i) {
        if (!((mask >> i) & 1)) continue;
        const float tx = (px + i % 4) * 32.0f, ty = (py + i / 4) * 32.0f;
        if (view3d()) {  // 3D: the cell lying on the terrain
            const SDL_FColor fill = ok[i] ? SDL_FColor{0.24f, 0.86f, 0.35f, 0.28f + 0.14f * pulse}
                                          : SDL_FColor{0.9f, 0.2f, 0.16f, 0.34f + 0.18f * pulse};
            const SDL_FColor rim{1, 1, 1, 0.38f + 0.24f * pulse};
            view3d()->fillGroundRect(tx, ty, tx + 32, ty + 32, fill, rim);
            continue;
        }
        const SDL_FRect rc{std::round((tx - camX) * cam_.zoom), std::round((ty - camY) * cam_.zoom), 32 * cam_.zoom,
                           32 * cam_.zoom};
        if (classicUi()) {
            // _image_placement_marker_buildable (frame 0) / _nonbuildable (frame 1).
            if (const render::Sprite* sp = sprites_->get(ok[i] ? 0 : 1, -1)) SDL_RenderTexture(r_, sp->texture, nullptr, &rc);
            continue;
        }
        if (ok[i]) SDL_SetRenderDrawColor(r_, 60, 220, 90, Uint8(72 + 36 * pulse));
        else SDL_SetRenderDrawColor(r_, 230, 50, 40, Uint8(88 + 46 * pulse));
        SDL_RenderFillRect(r_, &rc);
        SDL_SetRenderDrawColor(r_, 255, 255, 255, Uint8(100 + 60 * pulse));
        SDL_RenderRect(r_, &rc);
    }
    if (planPlacing_ && skin_ && !classicUi()) {  // build plans: say what the click does
        const std::string tag = render::tr("Plan: placed when ready");
        const float pad = skin_->px(3), w = skin_->textW(tag) + 2 * pad, h = skin_->lineH() + 2 * pad;
        const float x = std::clamp(mouseX_ + skin_->px(14), 0.f, std::max(0.f, float(viewW_) - w));
        const float y = std::clamp(mouseY_ + skin_->px(14), 0.f, std::max(0.f, float(viewH_) - h));
        skin_->fill({x, y, w, h}, render::Colour{14, 26, 44, 225});
        skin_->outline({x, y, w, h}, render::Colour{120, 190, 255, 220}, std::max(1.0f, skin_->px(1.0f)));
        skin_->label(tag, x + pad, y + pad, render::Colour{200, 230, 255, 255});
    }
    if (!valid || overUi(mouseX_, mouseY_) || mouseX_ < 0 || mouseY_ >= viewH_) return;
    bool warning = false;
    for (const auto& exit : game::placementExits(world, playerSide_, placingType_, px, std::max(1, py))) {
        warning |= exit.newlyBlocked;
        const float cx = exit.x * 32.f + 16.f, cy = exit.y * 32.f + 16.f;
        const float len = std::hypot(float(exit.dx), float(exit.dy));
        const float dx = exit.dx / len, dy = exit.dy / len;
        const auto project = [&](float forward, float lateral, SDL_FPoint& p) {
            const float x = cx + forward * dx - lateral * dy, y = cy + forward * dy + lateral * dx;
            if (view3d()) return view3d()->worldToScreen(x, y, 2.f, p.x, p.y);
            p = {(x - camX) * cam_.zoom, (y - camY) * cam_.zoom};
            return true;
        };
        // A filled arrow stays legible against refinery ramps and light concrete.
        SDL_FPoint shape[8];
        constexpr SDL_FPoint offsets[] = {{-10,-3}, {3,-3}, {3,-8}, {14,0}, {3,8}, {3,3}, {-10,3}};
        bool visible = true;
        SDL_Vertex vertices[7];
        const SDL_FColor colour = exit.newlyBlocked ? SDL_FColor{1.f,.30f,.19f,1.f} : SDL_FColor{.43f,.98f,.54f,1.f};
        const float bob = std::sin(float(nowMs) * 0.01f) * 2.5f;
        for (int i = 0; i < 7; ++i) {
            if (!project(offsets[i].x + bob, offsets[i].y, shape[i])) { visible = false; break; }
            vertices[i] = {shape[i], colour, {0, 0}};
        }
        if (!visible) continue;
        constexpr int triangles[] = {0,1,5, 0,5,6, 2,3,4};
        SDL_RenderGeometry(r_, nullptr, vertices, 7, triangles, 9);
        shape[7] = shape[0];
        SDL_SetRenderDrawColor(r_, 32, 24, 16, 255);
        SDL_RenderLines(r_, shape, 8);
    }
    if (warning) {
        const std::string message = render::tr("This will block the exit");
        const float pad = skin_->px(4), width = skin_->textW(message) + 2 * pad, height = skin_->lineH() + 2 * pad;
        const float x = std::clamp(mouseX_ + pad, 0.f, std::max(0.f, float(viewW_) - width));
        const float y = std::max(0.f, mouseY_ - height - pad);
        skin_->fill({x, y, width, height}, render::Colour{35, 18, 12, 240});
        skin_->label(message, x + pad, y + pad, render::UiSkin::kBad);
    }
}

// Time of day / Modern lighting (docs/enhanced-graphics.md "Lighting"): this frame's light from the
// settings (Cycle: from the game clock, so it is reproducible), the lamps for the view, bloom.
// Enhanced / 3D only; Original graphics and the classic view keep the old light.
// Wildlife (Settings::wildlife; render/wildlife.hpp, docs/enhanced-graphics.md "Wildlife"): render-only animals in
// the Enhanced 2D / 3D views; never touches the World or the game's RNG. Their clock is real time - a mouse hops at
// a mouse's pace at every GameSpeed (the game clock runs three times as fast at GameSpeed 100) - and stands still
// while the battle does (the Esc menu, the tactical pause); recordings step it by their fixed frame time. A load
// or a restart (the game clock jumps back) starts them over.
const render::Wildlife* Session::updateWildlife(const game::World& w, const float view[4], float night, float frameDt) {
    if (!settings_.wildlife || !settings_.enhanced()) {
        wildlife_.reset();
        return nullptr;
    }
    if (!wildlife_) wildlife_ = std::make_unique<render::Wildlife>();
    if (w.gameTicks() < wildTicks_) {
        wildlife_->reset();
        wildClock_ = 0;
    }
    wildTicks_ = w.gameTicks();
    if (!paused_ && !tacticalPaused_) wildClock_ += double(frameDt);
    render::FrameProbe::Scope ps("wildlifeUpd");
    wildlife_->update(w, wildClock_, view, night, mapRenderer_ ? mapRenderer_->showShroud : true);
    return wildlife_.get();
}

bool Session::prepareLighting(const game::World& w, bool threeD, const float view[4]) {
    light_ = render::SceneLight{};
    if (appliedGraphics_ == Settings::Graphics::Original) return false;
    // D2K_CYCLE_START (recordings, debug): game seconds added to the clock of the day / night cycle.
    static const double cycleStart = std::getenv("D2K_CYCLE_START") ? std::atof(std::getenv("D2K_CYCLE_START")) : 0.0;
    // Multiplayer "Sync day/night" (lobby rule): the shared Cycle clock from the game tick, whatever this player's
    // Time of day setting; Lighting stays this player's choice.
    const int synced = syncedDayNight();
    const double seconds =
        synced ? render::syncedCycleSeconds(synced, w.gameTicks(), tickAccumulator_)
               : (cfg_.presetPreview ? 0.0 : settings_.cyclePhase) + cycleStart + (double(w.gameTicks()) + tickAccumulator_) / 20.0;
    if (!synced) lastCycleSeconds_ = seconds;  // (the shared clock never moves this player's own cycle)
    const bool lite = settings_.deviceProfile == "lite";
    light_ = render::sceneLight(synced ? render::TimeOfDay::Cycle : static_cast<render::TimeOfDay>(settings_.timeOfDay),
                                static_cast<render::LightingStyle>(settings_.lighting), seconds, lite);
    if (light_.identity) return false;
    if (light_.bloom > 0 && !bloom_) bloom_ = std::make_unique<render::Bloom>(r_);
    if (light_.lamps > 0) {
        if (!sceneLights_) sceneLights_ = std::make_unique<render::SceneLights>(r_, data_->templates);
        // Building types drawn from a redesigned art: a 3D model, or an art-pack frame rendered from one (its own
        // hotspot, docs/enhanced-graphics.md "Alignment"): their lamps come from the model (scene_lights.hpp).
        const auto& T = data_->templates;
        redesignedTypes_.assign(formats::kMaxBuildingTypes, 0);
        const bool models = threeD && models3d_ && models3d_->active();
        for (int ty = 0; ty < int(T.bin.buildingCount) && ty < formats::kMaxBuildingTypes; ++ty) {
            if (models && models3d_->hasBuildingModel(ty)) {
                redesignedTypes_[std::size_t(ty)] = 2;  // 2 = a 3D model (its build-up band lights the ground at night)
                continue;
            }
            const int art = T.bin.buildings[ty].buildingArt;
            if (!artPack_ || art < 0 || art >= formats::kMaxBuildingArt) continue;
            const int first = T.buildingArtFirstFrame[art];
            int hx = 0, hy = 0;
            if (artPack_->hotspot(first + 1, hx, hy) || artPack_->hotspot(first, hx, hy)) redesignedTypes_[std::size_t(ty)] = 1;
        }
        // Units the same (a 3D model, or pack frames with their own hotspot): lamps only at the model's fx_light anchors.
        redesignedUnitTypes_.assign(formats::kMaxUnitTypes, 0);
        for (int ty = 0; ty < int(T.bin.unitCount) && ty < formats::kMaxUnitTypes; ++ty) {
            if (models && models3d_->hasUnitModel(ty)) {
                redesignedUnitTypes_[std::size_t(ty)] = 1;
                continue;
            }
            const int art = T.bin.units[ty].unitArt;
            if (!artPack_ || art < 0 || std::size_t(art) >= T.unitArtFirstFrame.size()) continue;
            int hx = 0, hy = 0;
            if (artPack_->hotspot(T.unitArtFirstFrame[std::size_t(art)], hx, hy)) redesignedUnitTypes_[std::size_t(ty)] = 1;
        }
        packAnchors_.setEffects(mapRenderer_->effects());
        sceneLights_->setDropIn(threeD && models3d_ && models3d_->active() ? models3d_.get() : nullptr);
        // Soft headlight beams (docs/enhanced-graphics.md "Headlight beams"): Headlights: Natural with Modern effects in
        // Enhanced 2D, and in 3D with the Reimagined look (3D Classic keeps the older hard-edged warm cones); Warm (the
        // default) = those warm cones everywhere.
        // HIDDEN in 0.0.4: a saved "natural" is ignored; only --headlights natural (development) turns it on.
        sceneLights_->setSoftBeams(settings_.headlights == Settings::Headlights::Natural && settings_.headlightsNaturalDev &&
                                   settings_.effects == Settings::Effects::Modern && (!threeD || settings_.reimagined));
        sceneLights_->update(w, light_, seconds, view, mapRenderer_->showShroud, mapRenderer_->effects(),
                             threeD ? static_cast<const render::EffectAnchors*>(view3d()) : packAnchors2D(), &redesignedTypes_,
                             &redesignedUnitTypes_);
    } else if (sceneLights_) {
        sceneLights_->update(w, light_, seconds, view, mapRenderer_->showShroud, nullptr, nullptr);  // clears
    }
    return true;
}

void Session::render(Ui& ui) {
    renderFrame(ui);
    static const bool inputCheckOn = [] { const char* e = std::getenv("D2K_INPUT_CHECK"); return e && *e && *e != '0'; }();
    if (inputCheckOn) inputCheck();
    if (net_) drawNetOverlay(ui);
    if (net_ && netBoard_) drawNetBoard(ui);
    if (replay_) drawReplayBar(ui);
}

void Session::renderFrame(Ui& ui) {
    syncGraphics();
    const bool showHealthOverlay = !paused_ && !chatOpen_ && !cheatsOpen_;
    mapRenderer_->repairHealthBars = showHealthOverlay && cursorMode_ == 2;
    mapRenderer_->allHealthBarsHeld = showHealthOverlay && (SDL_GetModState() & SDL_KMOD_ALT) != 0;
    if (modelsJob_.valid()) syncModels();  // setAsyncModels: swap the models in once they are read
    layout();
    game::World& world = *world_;
    const GameData& g = *data_;
    // Multiplayer: the renderers read Cell::shroud - show the local viewer's plane for this frame
    // (swapped back on every return; no tick runs inside render).
    struct ShroudView {
        game::World& w;
        bool on;
        explicit ShroudView(game::World& world) : w(world), on(world.multiplayer()) { if (on) w.swapViewShroud(); }
        ~ShroudView() { if (on) w.swapViewShroud(); }
    } shroudView(world);
    {
        // Art frames prepared in the background: queue the groups of the objects in play (a few times
        // a second), upload what is ready within a small budget (render/sprites.hpp).
        render::FrameProbe::Scope ps("artPump");
        if (artPrefetchFrame_++ % 8 == 0) {
            render::FrameProbe::Scope ps2("artQueue");
            // (touch profiles: only what the 2D view shows - the 3D view's camera has no such rectangle)
            const float view[4] = {cam_.x, cam_.y, cam_.x + viewW_ / cam_.zoom, cam_.y + viewH_ / cam_.zoom};
            const bool rect = lightPrefetch_ && !view3d();
            // Scroll-ahead: what the camera moves into - its movement over these 8 frames x 4 (about half a second
            // at 60 fps), at most a screen - is queued first, the view itself after it (the queue takes the newest
            // first), so the art is ready before it scrolls in instead of arriving in a burst (or built on the spot).
            const float dx = cam_.x - artPrefetchCamX_, dy = cam_.y - artPrefetchCamY_;
            artPrefetchCamX_ = cam_.x, artPrefetchCamY_ = cam_.y;
            if (rect && (dx != 0.0f || dy != 0.0f)) {
                const float vw = view[2] - view[0], vh = view[3] - view[1];
                const float ax = std::clamp(dx * 4.0f, -vw, vw), ay = std::clamp(dy * 4.0f, -vh, vh);
                const float ahead[4] = {view[0] + ax, view[1] + ay, view[2] + ax, view[3] + ay};
                mapRenderer_->prefetchArt(world, ahead);
            }
            mapRenderer_->prefetchArt(world, rect ? view : nullptr);
        }
        sprites_->pump(1.0);
    }
    const int viewW = drawW_, viewH = viewH_;  // the drawn battlefield (under a translucent panel too)
    const bool classic = classicUi();
    const bool peek = classicPeek();
    if (peekWasOn_ && !peek) snapCamera_ = true;  // 3D: back to the 3D camera without a glide
    peekWasOn_ = peek;
    // D2K_CAM_LOCK="tx ty" (check): the camera centred on that tile every frame, no glide (building-death shots).
    if (static const char* lock = std::getenv("D2K_CAM_LOCK"); lock) {
        float lx = 0, ly = 0;
        if (std::sscanf(lock, "%f %f", &lx, &ly) == 2) {
            cam_.x = lx * 32.0f - float(viewW_) / (2 * cam_.zoom);
            cam_.y = ly * 32.0f - float(viewH_) / (2 * cam_.zoom);
            snapCamera_ = true;
        }
    }
    // D2K_CAM_FOLLOW=carryall|ornithopter|frigate (the flyer checks, docs/3d-mode.md "Flyer motion"): the camera
    // centred on the player's first flyer of that kind (a carryall: one that carries / delivers a unit or comes
    // down for one).
    if (static const char* follow = std::getenv("D2K_CAM_FOLLOW"); follow) {
        const std::string want = follow;
        const int sb = want == "ornithopter" ? game::behaviour::kOrnithopter
                       : want == "frigate"   ? game::behaviour::kFrigate
                                             : game::behaviour::kCarryall;
        const game::World& fw = world;
        if (playerSide_ >= 0 && playerSide_ < int(fw.sides().size())) {
            const auto& sd = fw.sides()[std::size_t(playerSide_)];
            for (int i = sd.firstUnit; i >= 0; i = sd.nextObject(i)) {
                const game::Unit& u = sd.units[std::size_t(i)];
                if (!u.alive || !(u.flags & 0x40) || fw.unitTemplate(u).specialBehavior != sb) continue;
                if (sb == game::behaviour::kCarryall && !(u.flags & 0x20000100) && u.enemyIndex == game::kNoIndex) continue;
                cam_.x = float(u.posX) / 65536.0f - float(viewW_) / (2 * cam_.zoom);
                cam_.y = float(u.posY) / 65536.0f - float(game::fixToPixel(u.posZ) & 0xff) * 0.5f - float(viewH_) / (2 * cam_.zoom);
                snapCamera_ = true;
                break;
            }
        }
    }
    if (cfg_.mouseAt) {  // screenshot: a resting mouse at the requested point
        float x = cfg_.mouseAt->first, y = cfg_.mouseAt->second;
        if (classic) {
            toGame(x, y);
            rawMouseX_ = x;
            rawMouseY_ = y;
            if (classic_) classic_->forceTooltipRest();
        }
        mouseX_ = x;
        mouseY_ = y - float(mapTop_);
    }
    if (classic) {  // draw the original frame into the game-resolution target
        float tw = 0, th = 0;
        if (classicTarget_) SDL_GetTextureSize(classicTarget_, &tw, &th);
        if (!classicTarget_ || int(tw) != gameW_ || int(th) != gameH_) {
            if (classicTarget_) SDL_DestroyTexture(classicTarget_);
            classicTarget_ = SDL_CreateTexture(r_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, gameW_, gameH_);
        }
        if (classicTarget_) SDL_SetRenderTarget(r_, classicTarget_);
    }
    SDL_SetRenderDrawColor(r_, 0, 0, 0, 255);
    SDL_RenderClear(r_);
    if (classic) {
        const SDL_Rect bf = classic_->battlefield();
        SDL_SetRenderViewport(r_, &bf);
    }
    // Original: whole world pixels at an integer scale, like BattleFieldPosX/Y.
    const render::Camera cam = classic ? render::Camera{std::floor(cam_.x), std::floor(cam_.y), cam_.zoom} : cam_;
    // 2D: clip to the map itself as well - a view larger than a small map (zoomed out) must not
    // show what lies beyond its right / bottom edge (arriving carryalls and frigates, effects,
    // shadows hanging off the edge), which no shroud covers. 3D hides those itself.
    SDL_Rect mapClip{0, 0, viewW, viewH};
    // (Enhanced 2D with the Sandstorm: no clip - the storm beyond the map is opaque, and aircraft / projectiles over the
    // edge fly into it under it, dimmed by its soft edge band, instead of being cut at the border.)
    const bool stormBeyondMap = cameraBeyond() && mapRenderer_->showShroud && mapRenderer_->softShroud && !std::getenv("D2K_STORM_MAP_ONLY");
    if (!view3d() && !stormBeyondMap) {
        mapClip.w = std::clamp(int(std::ceil((g.scenario.width * 32.0f - cam.x) * cam.zoom)), 0, viewW);
        mapClip.h = std::clamp(int(std::ceil((g.scenario.height * 32.0f - cam.y) * cam.zoom)), 0, viewH);
    }
    SDL_SetRenderClipRect(r_, &mapClip);
    // Smooth motion: units/projectiles drawn between the last two ticks (render only; restored
    // right after the draw so the simulation keeps its exact positions).
    const bool smooth = settings_.smoothMotion;
    const Uint64 nowNs = SDL_GetTicksNS();  // monotonic
    const float frameDt = fixedStep_ > 0 ? float(fixedStep_)
                          : lastRenderNs_ ? std::min(0.1f, float(double(nowNs - lastRenderNs_) / 1e9)) : 0.0f;
    lastRenderNs_ = nowNs;
    // Smooth camera (Enhanced / 3D): the ground units' drawn positions also ease their starts / stops.
    const bool easeUnits = smoothCam() && appliedGraphics_ != Settings::Graphics::Original && !peek;
    // Smooth driving (Enhanced / 3D; render/smooth_drive.hpp): vehicles drive round their route's corners.
    // Modern movement: always on there - it draws the vehicles' true heading between the ticks
    // (no path faking: the simulation drives the curves itself).
    const bool driveOn = smooth && (settings_.smoothDriving || world.modernMovement()) &&
                         appliedGraphics_ != Settings::Graphics::Original && !peek;
    if (driveOn) drive_.beginFrame(double(world.gameTicks()) + tickAccumulator_, float(tickAccumulator_), frameDt);
    if (smooth) motion_.apply(world, float(tickAccumulator_), easeUnits ? frameDt : -1.0f, driveOn ? &drive_ : nullptr);
    const render::SmoothDrive* drive = driveOn ? &drive_ : nullptr;
    if (render::Effects* fx = mapRenderer_ ? mapRenderer_->effects() : nullptr) fx->setDrive(drive);
    // Vehicle animation: Modern (Enhanced / 3D): the hulls' render-only pose, from the drawn positions.
    const render::VehicleMotion* vm = nullptr;
    if (vehicleMotion_ && appliedGraphics_ != Settings::Graphics::Original &&
        settings_.vehicleAnimation == Settings::VehicleAnimation::Modern) {
        const double clock = double(world.gameTicks()) + tickAccumulator_;
        float vdt = vmClock_ < 0 ? 0.0f : float(std::clamp((clock - vmClock_) / 20.0, 0.0, 0.1));
        if (vmClock_ < 0 || clock < vmClock_ - 1) {  // a new game, a load: start over
            vehicleMotion_->reset();
            vdt = 0;
        }
        vmClock_ = clock;
        vehicleMotion_->update(world, vdt, drive, view3d() != nullptr);
        vm = vehicleMotion_.get();
    } else {
        vmClock_ = -1;
    }
    render3d::Renderer3D::Options o3;
    if (view3d()) {  // 3D mode (docs/3d-mode.md): the 2.5D battlefield instead of the 2D map
        o3.showShroud = mapRenderer_->showShroud;
        o3.shroudFade = shroudFadeWanted();
        o3.playerSide = playerSide_;
        o3.healthBars = static_cast<int>(mapRenderer_->allHealthBarsHeld ? Settings::HealthBars::Always : settings_.healthBars);
        o3.repairHealthBars = mapRenderer_->repairHealthBars;
        o3.groupNumbers = groupNumbersMode();
        o3.infantryScale = infantryScaleDrawn();
        if (models3d_) models3d_->setInfantryScale(o3.infantryScale);  // (also read by the model picking)
        o3.infantrySprites = infantrySprites3d();
        if (models3d_) models3d_->setInfantrySprites(o3.infantrySprites);  // (before the model pass and the picking)
        o3.groupFont = skin_ ? skin_->font(true) : nullptr;
        o3.groups = &groups_;
        if (groupFlashGrp_ >= 1 && groupFlashGrp_ <= 10) {
            const Uint64 nowMs = SDL_GetTicks();
            const float elapsed = float(nowMs >= groupFlashMs_ ? nowMs - groupFlashMs_ : 0);
            if (elapsed < 340.0f) {
                o3.flashGroup = groupFlashGrp_;
                o3.flashGroupStrength = 1.0f - elapsed / 340.0f;
            }
        }
        o3.designedTerrain = settings_.terrain3dDesigned();
        o3.faithfulTerrain = settings_.terrain3d == Settings::Terrain3D::Faithful;
        o3.shadowMap = settings_.shadows3d;
        o3.reimagined = settings_.reimagined;
        o3.groundDetail = static_cast<int>(settings_.groundDetail);  // (Off, Sparse, Dense = 0, 1, 2)
        o3.dustHaze = settings_.dustHaze;
        o3.groundDust = settings_.groundDust;
        o3.aerialHaze = settings_.aerialHaze;
        o3.sandDrift = settings_.sandDrift;
        o3.sandstormShroud = settings_.sandstormShroud();
        o3.stormLightning = settings_.stormLightning;
        o3.mapSurroundings = settings_.mapSurroundings;
        o3.mapSurroundingsFull = settings_.mapSurroundingsFull;
        o3.naturalGrade = naturalGradeWanted();
        // Photo terrain / ambient occlusion (docs/3d-mode.md; the renderer applies them on a Reimagined terrain only
        // and reads D2K_PHOTO_OFF / D2K_SSAO_OFF itself).
        o3.photoTerrain = settings_.photoTerrain;
        o3.ambientOcclusion = settings_.ambientOcclusion;
        {  // Vehicle wrecks (docs/3d-mode.md "Vehicle wrecks"; D2K_WRECKS_OFF=1: off whatever the setting says)
            static const bool wrecksOff = std::getenv("D2K_WRECKS_OFF") != nullptr;
            o3.vehicleWrecks = settings_.vehicleWrecks && !wrecksOff;
        }
        o3.dropInPlacement = models3d_ && models3d_->active() && settings_.buildingPlacement == Settings::BuildingPlacement::DropIn;
        o3.packAnchors = packAnchors_.empty() ? nullptr : &packAnchors_;  // building sprites from the pack
        o3.snapCamera = snapCamera_;
        snapCamera_ = false;
        {  // 3D resolution (Settings::resolution3d; Auto: platform/resolution3d.hpp)
            const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(SDL_GetRenderWindow(r_)));
            double targetMs = 1000.0 / double(mode && mode->refresh_rate > 0 ? mode->refresh_rate : 60.0f);
            if (settings_.fpsLimit > 0) targetMs = std::max(targetMs, 1000.0 / settings_.fpsLimit);
            // (not while the app throttles the frames on purpose - an unfocused or minimized window runs at 30 / 10 fps,
            // which Auto would read as a GPU too slow and step down to its floor)
            const SDL_WindowFlags wf = SDL_GetWindowFlags(SDL_GetRenderWindow(r_));
            const bool throttled = (wf & SDL_WINDOW_MINIMIZED) || !(wf & SDL_WINDOW_INPUT_FOCUS);
            const bool measure = cfg_.liveTiming && fixedStep_ <= 0 && !paused_ && !snapCamera_ && !throttled;
            o3.renderScale = res3d_.update(settings_.resolution3d, viewW, viewH, settings_.msaa, double(frameDt) * 1000.0,
                                           double(frameCpuNs_) / 1e6, targetMs, measure);
            o3.renderScaleMax = settings_.resolution3d > 0 ? o3.renderScale : Resolution3D::cap(viewW, viewH, settings_.msaa);
        }
        view3d()->constrainPose(camYaw_, camTilt_);
        view3d()->setVehicleMotion(vm);
        view3d()->setSmoothDrive(drive);
        view3d()->setTickPhase(smooth ? float(tickAccumulator_) : 0.0f);
        // Building placement: Drop-in (render/building_dropin.hpp): the models fall, land and unfold.
        // Assemble (render/building_assemble.hpp): they are built up from the ground part by part.
        if (models3d_) {
            // Flyer motion (render3d/flyer_motion.hpp; docs/3d-mode.md "Flyer motion"): the Reimagined look with
            // Modern vehicle animation and Modern effects (3D Classic / Original animation: the rigid original flight).
            models3d_->setFlyerMotion(settings_.reimagined && settings_.vehicleAnimation == Settings::VehicleAnimation::Modern &&
                                          settings_.effects == Settings::Effects::Modern,
                                      !paused_ && !tacticalPaused_);
            models3d_->setDropIn(settings_.buildingPlacement == Settings::BuildingPlacement::DropIn);
            models3d_->setAssemble(settings_.buildingPlacement == Settings::BuildingPlacement::Assemble);
        }
        const render3d::CameraPose pose{cam_.x + viewW / (2 * cam_.zoom), cam_.y + viewH / (2 * cam_.zoom), cam_.zoom, camYaw_,
                                        camTilt_};
        {  // time of day / lighting: the ground rectangle the 3D view sees (about twice the 2D one)
            float view[4] = {pose.cx - viewW / cam_.zoom, pose.cy - viewH / cam_.zoom, pose.cx + viewW / cam_.zoom,
                             pose.cy + viewH / cam_.zoom};
            // ... grown to the camera's whole ground footprint (last frame's camera): a wide (21:9) or tilted view
            // sees further to the sides / the far edge than that rectangle, and lamps there went dark.
            if (const render3d::Renderer3D* v = view3d(); v && v->ready()) {
                const render3d::Camera3D& c = v->camera();
                const float w = float(c.viewW()), h = float(c.viewH());
                const float mapW = world.width() * 32.0f, mapH = world.height() * 32.0f;
                const float pts[8][2] = {{0, 0}, {0.5f, 0}, {1, 0}, {0, 0.5f}, {1, 0.5f}, {0, 1}, {0.5f, 1}, {1, 1}};
                for (const auto& p : pts) {
                    float gx = 0, gy = 0;
                    c.groundPoint(p[0] * w, p[1] * h, gx, gy);
                    view[0] = std::min(view[0], std::max(gx, -64.0f));
                    view[1] = std::min(view[1], std::max(gy, -64.0f));
                    view[2] = std::max(view[2], std::min(gx, mapW + 64));
                    view[3] = std::max(view[3], std::min(gy, mapH + 64));
                }
            }
            const bool lit3d = prepareLighting(world, true, view);
            o3.wildlife = updateWildlife(world, view, lit3d ? light_.lamps : 0.0f, frameDt);  // (render/wildlife.hpp)
            if (lit3d) {
                // Realistic grade: the Modern day's warm cast held back (the graded ground is paler, not oranger).
                if (naturalGradeWanted()) render::calmDayCast(light_);
                o3.light = &light_;
                o3.lamps = sceneLights_ && light_.lamps > 0 ? sceneLights_.get() : nullptr;
                o3.bloom = bloom_.get();
            }
            // Aerial haze (Reimagined; docs/3d-mode.md "Aerial haze"): its gentle day bloom on the brightest sand, also
            // with the Classic lighting (the renderer picks the strength; not on the lite profile).
            if (settings_.reimagined && settings_.aerialHaze && !o3.bloom && settings_.deviceProfile != "lite") {
                if (!bloom_) bloom_ = std::make_unique<render::Bloom>(r_);
                o3.bloom = bloom_.get();
            }
            o3.hdr = hdrIfOn();
            // Realistic grade without the HDR scene: the tone map's shader grades the 8-bit picture.
            if (o3.naturalGrade && !o3.hdr) {
                if (!hdr_) hdr_ = std::make_unique<render::Hdr>(r_);
                o3.gradePass = hdr_->available() ? hdr_.get() : nullptr;
            }
        }
        if (render::Effects* fx = mapRenderer_->effects()) {  // Modern effects, drawn in world space
            // Emitters cull to a ground rectangle: the 3D view sees about twice the 2D one.
            const render::Camera wide{pose.cx - viewW / cam_.zoom, pose.cy - viewH / cam_.zoom, cam_.zoom * 0.5f};
            mapRenderer_->setEffectClock(double(world.gameTicks()) + tickAccumulator_);
            fx->setDetail(effectDetail());
            fx->setIntensity(static_cast<render::FxIntensity>(settings_.effectsIntensity));  // (same order: Clean, Balanced, Cinematic)
            fx->setCardTilt(camTilt_);  // effects on building art stand on the cards (render3d)
            fx->setAnchors(view3d());   // ... or leave the models' anchors (refinery flues)
            fx->setVehicleAnimation(vm != nullptr);
            fx->recordEvents(settings_.reimagined);  // the cinematic particles (render3d/cinematic_fx.*)
            fx->setVehicleHulks(false);  // (3D draws its own: render3d/wrecks.*)
            {  // Aircraft crashes (with the vehicle wrecks: docs/3d-mode.md "Aircraft crashes")
                static const bool wrecksOff = std::getenv("D2K_WRECKS_OFF") != nullptr;
                fx->airCrashes(settings_.reimagined && settings_.vehicleWrecks && !wrecksOff && models3d_ && models3d_->active());
            }
            fx->setDropInDust(!settings_.reimagined);  // Reimagined: the cinematic particles raise the landing dust
            const bool modelsOn = models3d_ && models3d_->active();
            fx->setDropIn(modelsOn && models3d_->dropIn() ? models3d_.get() : nullptr);        // landing dust
            fx->setAssembly(modelsOn && models3d_->assemble() ? models3d_.get() : nullptr);  // outline, dust, sparks
            render::FrameProbe::Scope ps("fxUpdate3d");
            mapRenderer_->updateEffects(world, wide, viewW, viewH);
            fx->airCrashes(false);
            fx->setCardTilt(-1);
            fx->setAnchors(nullptr);
            fx->setDropIn(nullptr);
            fx->setAssembly(nullptr);
            playDropInSounds(world, *fx);
            o3.effects = fx;
            o3.shakeX = fx->shakeX();
            o3.shakeY = fx->shakeY();
        }
        {
            render::FrameProbe::Scope ps("3dRender");
            view3d()->render(world, pose, viewW, viewH, frameDt, o3);
        }
        {
            render::FrameProbe::Scope ps("3dOverlays");
            view3d()->drawOverlays(world, o3);
        }
        frameCpuNs_ = updateStartNs_ ? SDL_GetTicksNS() - updateStartNs_ : 0;
        if (render::FrameProbe::get().on) render::FrameProbe::get().add("3dScale%", Uint64(o3.renderScale * 100.0f * 1e6f));
        if (render::Effects* fx = mapRenderer_->effects()) fx->drawPost(viewW, viewH);
    } else if (peek) {
        // Classic view: the original-graphics battlefield. The Modern effects keep running unseen
        // (so they do not jump when the view returns); the designed terrain chunks stay baked.
        if (mapRenderer_->effects()) {
            mapRenderer_->setEffectClock(double(world.gameTicks()) + tickAccumulator_);
            mapRenderer_->updateEffects(world, cam, viewW, viewH);
        }
        mapRenderer_->wildlife = nullptr;
        drawClassicPeek(world, g.scenario, viewW, viewH);
    } else {
        mapRenderer_->setEffectClock(double(world.gameTicks()) + tickAccumulator_);
        // Time of day / lighting (Enhanced only): the grade over the map, the lamps, bloom, and the
        // light the terrain is baked under.
        const float view[4] = {cam.x, cam.y, cam.x + viewW / cam.zoom, cam.y + viewH / cam.zoom};
        bool lit = false;
        {
            render::FrameProbe::Scope ps("lighting");
            lit = prepareLighting(world, false, view);
        }
        mapRenderer_->wildlife = mapRenderer_->classicSelection ? nullptr : updateWildlife(world, view, lit ? light_.lamps : 0.0f, frameDt);
        mapRenderer_->lighting = lit ? &light_ : nullptr;
        mapRenderer_->sceneLights = lit && light_.lamps > 0 ? sceneLights_.get() : nullptr;
        mapRenderer_->bloom = lit ? bloom_.get() : nullptr;
        mapRenderer_->hdr = lit ? hdrIfOn() : nullptr;
        {
            // The sun of this view (the faithful bake: west-south-west; else north-west).
            const bool faithful = baker_ && baker_->style() == render3d::TerrainStyle::Faithful;
            const render3d::Vec3 b = faithful ? render3d::DesignedTerrain::faithfulBakeSun() : render3d::Terrain::sunDirection();
            const float base[3] = {b.x, b.y, b.z};
            float sunNow[3];
            light_.sunDirection(base, sunNow);
            light_.grade(0.62f, 0.55f, sunNow[1], mapRenderer_->lightingGrade);
            for (int i = 0; i < 3; ++i) mapRenderer_->wildlifeSun[i] = sunNow[i];
            mapRenderer_->shadowBaseBearing = std::atan2(-b.x, b.z) * 180.0f / 3.14159265f;  // where the base sun's shadows fall
            if (baker_) {
                // Baked under the light divided by the grade (Cycle: the Day light; the grade then
                // follows the clock over the baked picture).
                const render::SceneLight bl =
                    (settings_.timeOfDay == Settings::TimeOfDay::Cycle || syncedDayNight()) && lit
                        ? render::sceneLight(render::TimeOfDay::Day, static_cast<render::LightingStyle>(settings_.lighting))
                        : light_;
                render3d::TerrainBaker::Light L;
                if (lit && !bl.identity) {
                    float sunB[3], g[3];
                    bl.sunDirection(base, sunB);
                    bl.grade(0.46f, 0.78f, sunB[1], g);  // the bake's own ambient / diffuse
                    L.dAz = bl.dAz;
                    L.elK = bl.elK;
                    L.sat = bl.sat;
                    for (int i = 0; i < 3; ++i) {
                        L.sun[i] = bl.sun[i] / std::max(0.05f, g[i]);
                        L.amb[i] = bl.amb[i] / std::max(0.05f, g[i]);
                    }
                }
                baker_->setLight(L);
            }
        }
        // Enhanced "Terrain: Designed": the baked chunks instead of the tiles (built on the first
        // frame, then only the chunks whose spice / concrete changed).
        {
            render::FrameProbe::Scope ps("bakeUpd");
            mapRenderer_->terrainLayer = baker_ && baker_->update(world, atlas_.get()) ? baker_.get() : nullptr;
        }
        mapRenderer_->packAnchors = packAnchors2D();  // weld flashes / sparks in the redesigned works
        if (render::Effects* fx = mapRenderer_->effects()) {
            fx->setAnchors(mapRenderer_->packAnchors);
            fx->setDetail(effectDetail());
            fx->setIntensity(static_cast<render::FxIntensity>(settings_.effectsIntensity));  // (same order: Clean, Balanced, Cinematic)
            fx->setVehicleAnimation(vm != nullptr);
            // Vehicle wrecks, 2D: charred sprite hulks (render/effects_hulks.cpp; docs/enhanced-graphics.md "Vehicle wrecks").
            fx->setVehicleHulks(settings_.vehicleWrecks);
        }
        {  // Enhanced 2D wind (render/wind_layer.hpp; docs/enhanced-graphics.md "Dust haze and sand drift"): the same
           // settings as the Reimagined 3D dust haze / sand drift (and the same env switches).
            static const bool hazeOff = std::getenv("D2K_HAZE_OFF") != nullptr;
            static const bool driftOff = std::getenv("D2K_SAND_DRIFT_OFF") != nullptr;
            const bool enhanced2d = settings_.enhanced() && !mapRenderer_->classicSelection;
            mapRenderer_->dustHaze2d = enhanced2d && settings_.dustHaze && !hazeOff;
            mapRenderer_->sandDrift2d = enhanced2d && settings_.sandDrift && !driftOff;
        }
        mapRenderer_->vehicleMotion = vm;
        mapRenderer_->shroudFadeDt = frameDt;
        mapRenderer_->shroudFade = shroudFadeWanted();
        mapRenderer_->orderFeedback = &orderFeedback_;
        mapRenderer_->groupNumbers = mapRenderer_->classicSelection ? 0 : groupNumbersMode();
        mapRenderer_->infantryScale = mapRenderer_->classicSelection ? 1.0f : infantryScaleDrawn();
        mapRenderer_->groupFont = skin_ ? skin_->font(true) : nullptr;
        mapRenderer_->groups = &groups_;
        mapRenderer_->flashGroup = -1;
        mapRenderer_->flashGroupStrength = 0.0f;
        if (groupFlashGrp_ >= 1 && groupFlashGrp_ <= 10) {
            const Uint64 nowMs = SDL_GetTicks();
            const float elapsed = float(nowMs >= groupFlashMs_ ? nowMs - groupFlashMs_ : 0);
            if (elapsed < 340.0f) {
                mapRenderer_->flashGroup = groupFlashGrp_;
                mapRenderer_->flashGroupStrength = 1.0f - elapsed / 340.0f;
            }
        }
        {
            render::FrameProbe::Scope ps("mapDraw");
            mapRenderer_->draw(world, g.scenario, cam, viewW, viewH);
        }
        mapRenderer_->vehicleMotion = nullptr;
        if (render::Effects* fx = mapRenderer_->effects()) fx->setAnchors(nullptr);
        mapRenderer_->packAnchors = nullptr;
    }
    if (static const char* logPath = std::getenv("D2K_DRIVE_LOG"); logPath && *logPath) {
        // Debug (Smooth driving): per frame the drawn position / body / turret facing of side 0's
        // first units (t = game ticks + the fraction into the next one).
        static std::FILE* f = std::fopen(logPath, "w");
        const render::Effects* fx = mapRenderer_ ? mapRenderer_->effects() : nullptr;
        const game::Side& sd = world.sides()[0];
        int n = 0;
        for (int i = sd.firstUnit; i >= 0 && f && n < 4; i = sd.nextObject(i), ++n) {
            const game::Unit& u = sd.units[std::size_t(i)];
            const render::Effects::UnitVisual* v = fx ? fx->unitVisual(0, i) : nullptr;
            std::fprintf(f, "%.4f,%d,%.3f,%.3f,%.3f,%.3f,%d,%d,%d\n", double(world.gameTicks()) + tickAccumulator_, i,
                         double(u.posX) / 65536.0, double(u.posY) / 65536.0, v ? double(v->facing) : double(u.facing),
                         v ? double(v->turret) : double(u.facingTurret), u.facing, u.facingTurret, int(u.posSteps));
        }
    }
    if (!paused_ && !chatOpen_ && !cheatsOpen_ && (SDL_GetModState() & SDL_KMOD_SHIFT)) {
        drawMoveRoutes(r_, world, playerSide_, [&](float x, float y, float& sx, float& sy) {
            if (view3d()) return view3d()->worldToScreen(x, y, 0, sx, sy);
            sx = (x - cam.x) * cam.zoom;
            sy = (y - cam.y) * cam.zoom;
            return true;
        });
    }
    if (smooth) motion_.restore(world);
    if (!mapRenderer_->classicSelection && !peek) {  // Enhanced / 3D order markers (Original: puffs in MapRenderer)
        if (view3d())
            orderFeedback_.drawModern(r_, world, [&](float x, float y, float& sx, float& sy) {
                return view3d()->worldToScreen(x, y, 0, sx, sy);
            });
        else
            orderFeedback_.drawModern(r_, world, [&](float x, float y, float& sx, float& sy) {
                sx = (x - cam.x) * cam.zoom;
                sy = (y - cam.y) * cam.zoom;
                return true;
            });
        if (net_) {  // co-op partner markers and map pings
            if (view3d())
                drawNetMarkers(ui, [&](float x, float y, float& sx, float& sy) { return view3d()->worldToScreen(x, y, 0, sx, sy); }, 1.0f);
            else
                drawNetMarkers(ui, [&](float x, float y, float& sx, float& sy) {
                    sx = (x - cam.x) * cam.zoom;
                    sy = (y - cam.y) * cam.zoom;
                    return true;
                }, cam.zoom);
        }
    }
    if (!paused_) orderFeedback_.update(frameDt);
    drawWeaponRanges(world, cam);
    drawSuperweaponReticle(cam);
    // Golden locator ring following the unit jumped to via an Idle Harvester / Idle Units badge (~950 ms).
    if (!classic && unitLocator_.sinceMs > 0) {
        const Uint64 locNow = SDL_GetTicks();
        const Uint64 age = locNow >= unitLocator_.sinceMs ? locNow - unitLocator_.sinceMs : 9999;
        if (unitLocator_.side != playerSide_ || unitLocator_.side < 0 || unitLocator_.side >= int(world.sides().size())) {
            unitLocator_.sinceMs = 0;
        } else {
            const auto& s = world.sides()[std::size_t(unitLocator_.side)];
            if (age >= 950 || unitLocator_.index < 0 || unitLocator_.index >= int(s.units.size()) ||
                !s.units[std::size_t(unitLocator_.index)].alive ||
                s.units[std::size_t(unitLocator_.index)].bornTick != unitLocator_.bornTick) {
                unitLocator_.sinceMs = 0;
            } else {
                const auto& u = s.units[std::size_t(unitLocator_.index)];
                const float wx = float(game::fixToPixel(u.posX)), wy = float(game::fixToPixel(u.posY));
                float sx = 0.0f, sy = 0.0f;
                bool ok = false;
                if (view3d()) ok = view3d()->worldToScreen(wx, wy, 2.0f, sx, sy) && std::isfinite(sx) && std::isfinite(sy);
                else { sx = (wx - cam.x) * cam.zoom; sy = (wy - cam.y) * cam.zoom; ok = true; }
                if (ok) {
                    const float uFrac = float(age) / 950.0f;
                    const float fade = 1.0f - uFrac;
                    const float scale = view3d() ? ppp_ : cam.zoom;
                    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
                    for (int w = 0; w < 2; ++w) {
                        const float p = std::fmod(uFrac * 2.0f + float(w) * 0.5f, 1.0f);
                        const float ease = 1.0f - (1.0f - p) * (1.0f - p);
                        const float rx = (34.0f - 20.0f * ease) * scale;
                        const float ry = rx * 0.72f;
                        SDL_FPoint ring[25];
                        for (int ri = 0; ri <= 24; ++ri) {
                            const float a = float(ri) * 6.2831853f / 24.0f;
                            ring[ri] = {sx + rx * std::cos(a), sy + ry * std::sin(a)};
                        }
                        SDL_SetRenderDrawColor(r_, 255, 224, 110, Uint8(std::clamp(int((1.0f - p) * fade * 255.0f), 0, 255)));
                        SDL_RenderLines(r_, ring, 25);
                    }
                }
            }
        }
    }
    drawStatusOverlays(world, cam);
    drawKillPopups(world, cam);
    drawWormWarnings(world, cam);
    drawVeteranChevrons(world, cam);
    drawPromotions(world, cam);
    drawOffscreenThreat(cam);
    drawBuildPlans(world);
    drawPlacement(world);
    if (settings_.rallyPoints && view3d()) {  // 3D: the same flag, projected onto the terrain
        drawRallyPoint(
            r_, world, playerSide_,
            [&](float x, float y, float& sx, float& sy) { return view3d()->worldToScreen(x, y, 0, sx, sy); },
            std::max(1.0f, view3d()->pixelsPerWorld(cam_.x + viewW / (2 * cam_.zoom), cam_.y + viewH / (2 * cam_.zoom))));
    }
    if (cheatMenu_ && cheatMenu_->placing() && mouseX_ < viewW_ && mouseY_ >= 0 && view3d()) {
        float wx = 0, wy = 0;
        screenToWorld(mouseX_, mouseY_, wx, wy, false);
        cheatMenu_->drawPlacement(
            ui, world, wx, wy,
            [&](int tx, int ty, SDL_FColor fill, SDL_FColor outline) {
                view3d()->fillGroundRect(tx * 32.0f, ty * 32.0f, tx * 32.0f + 32, ty * 32.0f + 32, fill, outline);
            },
            [&](float x, float y, float& sx, float& sy) { return view3d()->worldToScreen(x, y, 0, sx, sy); });
    }
    if (settings_.rallyPoints && !view3d())  // selected factory's rally point (not original)
        drawRallyPoint(r_, world, playerSide_, classic ? std::floor(cam_.x) : cam_.x, classic ? std::floor(cam_.y) : cam_.y,
                       cam_.zoom);
    if (cheatMenu_ && cheatMenu_->placing() && mouseX_ < viewW_ && mouseY_ >= 0 && !view3d()) {
        const float camX = classic ? std::floor(cam_.x) : cam_.x, camY = classic ? std::floor(cam_.y) : cam_.y;
        cheatMenu_->drawPlacement(r_, ui, world, cam_.x + mouseX_ / cam_.zoom, cam_.y + mouseY_ / cam_.zoom, camX, camY,
                                  cam_.zoom, classic ? sprites_.get() : nullptr);
    }
    // The original counts the attack-order flicker down once per drawn frame at 60 fps (BlitVehicles
    // 0x428e30): 7 frames, grey on 7, 6, 3, 2 = two short blinks in ~0.12 s. Here at 60 steps per
    // second whatever the display rate (a 120 Hz display used to halve it).
    if (!paused_ && !tacticalPaused_) {
        flickerClock_ = std::min(flickerClock_ + double(frameDt), 8.0 / 60.0);
        for (; flickerClock_ >= 1.0 / 60.0; flickerClock_ -= 1.0 / 60.0) world.decayFlicker();
    }
    refreshBoxAnchor();
    if (leftDown_ && (std::abs(mouseX_ - leftX_) > 3 || std::abs(mouseY_ - leftY_) > 3)) {
        const SDL_FRect box{std::min(leftX_, mouseX_), std::min(leftY_, mouseY_), std::abs(mouseX_ - leftX_),
                            std::abs(mouseY_ - leftY_)};
        // Live preview highlight on own units inside the drag box before mouse release (Enhanced / 3D).
        // Matches originalBoxSelect's eligibility and hit-test rules (DrawnScope, 0x140/LeavingBuilding,
        // unitInScreenBox in 3D, ground (posX, posY) in 2D).
        int boxedCount = 0;
        if (!classic && playerSide_ >= 0 && playerSide_ < int(world.sides().size())) {
            const DrawnScope drawn(*this);
            const auto& me = world.sides()[std::size_t(playerSide_)];
            const int wx0 = int(cam_.x + box.x / cam_.zoom), wx1 = int(cam_.x + (box.x + box.w) / cam_.zoom);
            const int wy0 = int(cam_.y + box.y / cam_.zoom), wy1 = int(cam_.y + (box.y + box.h) / cam_.zoom);
            SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
            const float prePulse = 0.5f + 0.5f * std::sin(float(SDL_GetTicks()) * 0.014f);
            SDL_SetRenderDrawColor(r_, 145, 255, 165, Uint8(175 + 75 * prePulse));
            // (originalBoxSelect's box test, without its selected-unit check: the screen point when in the box)
            auto boxed = [&](const game::Unit& u, float& sx, float& sy) {
                if (!u.alive || u.state == game::UnitState::Dead || (u.flags & game::unit_flags::kExcluded)) return false;
                if ((u.state == game::UnitState::LeavingBuilding && u.posSteps == 0) || int(u.state) == 0x11) return false;
                if (u.flags & 0x140) return false;
                const int upx = game::fixToPixel(u.posX), upy = game::fixToPixel(u.posY);
                if (view3d()) {
                    if (!unitInScreenBox(u, leftX_, leftY_, mouseX_, mouseY_)) return false;
                    const float uz = float(game::fixToPixel(u.posZ) & 0xff);
                    return view3d()->worldToScreen(float(upx), float(upy), uz, sx, sy);
                }
                if (!(wx0 < upx && upx < wx1 && wy0 < upy && upy < wy1)) return false;
                sx = (float(upx) - cam_.x) * cam_.zoom;
                sy = (float(upy) - cam_.y) * cam_.zoom;
                return true;
            };
            bool skipHarvesters = false;  // (boxSkipsHarvester: anything else in the box)
            for (int i = me.firstUnit; i >= 0 && !skipHarvesters; i = me.nextObject(i)) {
                float sx = 0, sy = 0;
                skipHarvesters = boxed(me.units[std::size_t(i)], sx, sy) && !boxSkipsHarvester(me.units[std::size_t(i)]);
            }
            for (int i = me.firstUnit; i >= 0; i = me.nextObject(i)) {
                const auto& u = me.units[std::size_t(i)];
                float sx = 0, sy = 0;
                if (!boxed(u, sx, sy) || (skipHarvesters && boxSkipsHarvester(u))) continue;
                ++boxedCount;
                if (u.selected) continue;
                const auto& ut = data_->templates.bin.units[u.type];
                const float r = (ut.isInfantry ? 9.0f : 14.0f) * (view3d() ? 1.0f : cam_.zoom) * (1.0f + 0.08f * prePulse);
                const float len = std::clamp(r * 0.45f, 3.0f, 8.0f);
                const float xs[2] = {sx - r, sx + r}, ys[2] = {sy - r, sy + r};
                for (float x : xs)
                    for (float y : ys) {
                        const float dx = x < sx ? 1.f : -1.f, dy = y < sy ? 1.f : -1.f;
                        SDL_RenderLine(r_, x, y, x + dx * len, y);
                        SDL_RenderLine(r_, x, y, x, y + dy * len);
                    }
            }
        }
        const render::Colour boxTint = (!classic && skin_) ? skin_->accent() : render::Colour{255, 255, 255, 255};
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(r_, boxTint.r, boxTint.g, boxTint.b, classic ? 40 : 32);
        SDL_RenderFillRect(r_, &box);
        SDL_SetRenderDrawColor(r_, classic ? 255 : Uint8((int(boxTint.r) + 255) / 2),
                               classic ? 255 : Uint8((int(boxTint.g) + 255) / 2),
                               classic ? 255 : Uint8((int(boxTint.b) + 255) / 2), 225);
        SDL_RenderRect(r_, &box);
        if (!classic && skin_ && boxedCount > 0) {
            const std::string cnt = std::to_string(boxedCount);
            const float ts = skin_->ts() * 0.9f;
            const float tw = skin_->textW(cnt, ts, true), th = skin_->textH(ts);
            const float pw = std::round(tw + skin_->px(8.0f)), ph = std::round(th + skin_->px(2.0f));
            const float bx = std::clamp(mouseX_ + skin_->px(8.0f), 2.0f, std::max(2.0f, float(viewW_) - pw - 2.0f));
            const float by = std::clamp(mouseY_ + skin_->px(8.0f), 2.0f, std::max(2.0f, float(viewH_) - ph - 2.0f));
            const SDL_FRect badge{std::round(bx), std::round(by), pw, ph};
            skin_->fill(badge, render::Colour{18, 15, 11, 215});
            skin_->outline(badge, render::Colour{boxTint.r, boxTint.g, boxTint.b, 235}, std::max(1.0f, skin_->px(1.0f)));
            skin_->label(cnt, badge.x + (badge.w - tw) * 0.5f, badge.y + (badge.h - th) * 0.5f, render::UiSkin::kGold, ts, true);
        }
    }
    if (peek) drawClassicPeekLabel();
    // Overlays: mission messages (top-left), mission timer (top centre), game end banner.
    messageLog_.erase(std::remove_if(messageLog_.begin(), messageLog_.end(),
                                     [&](const LogLine& l) { return l.until <= world.gameTicks(); }),
                      messageLog_.end());
    float my = classic ? 10 : phone_ ? hud_->barBottom() + 6 * ppp_ : command_->topBarH() + skin_->px(8);
    float mx = 12 * ppp_;
    if (phone_ && minimapArea_.w > 0) mx = minimapArea_.x + minimapArea_.w + 8 * ppp_;
    else if (phone_) mx = safe_.x + 8 * ppp_;
    const Uint64 msgNowMs = SDL_GetTicks();
    for (auto& l : messageLog_) {
        if (classic) break;  // drawn by the original UI
        if (l.bornMs == 0) l.bornMs = msgNowMs;
        const float inT = std::clamp(float(msgNowMs >= l.bornMs ? msgNowMs - l.bornMs : 0) / 180.0f, 0.0f, 1.0f);
        const float eased = 1.0f - (1.0f - inT) * (1.0f - inT);
        const float ticksLeft = l.until > world.gameTicks() ? float(l.until - world.gameTicks()) : 0.0f;
        const float outT = std::clamp(ticksLeft / 30.0f, 0.0f, 1.0f);
        const float alpha = std::min(eased, outT);
        const float slideX = (1.0f - eased) * 18.0f * ppp_;
        const float padX = 6.0f * ppp_, padY = 2.0f * ppp_;
        const float tw = text_->width(l.text, ppp_), th = text_->height(ppp_);
        if (skin_) {
            const SDL_FRect bg{std::round(mx - slideX - padX), std::round(my - padY),
                               std::round(tw + 2 * padX + 3.0f * ppp_), std::round(th + 2 * padY)};
            skin_->fill(bg, render::Colour{18, 13, 9, Uint8(std::clamp(int(alpha * 175.0f), 0, 175))});
            const render::Colour ac = skin_->accent();
            skin_->fill({bg.x, bg.y, std::max(2.0f, 2.5f * ppp_), bg.h},
                        render::Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(alpha * 225.0f), 0, 225))});
        }
        // One font pixel per window point (2x2 output pixels at Render resolution: Full on Retina).
        text_->draw(l.text, mx - slideX + 2.0f * ppp_, my,
                    render::Colour{240, 225, 190, Uint8(std::clamp(int(alpha * 255.0f), 0, 255))}, ppp_);
        my += th + 6.0f * ppp_;
    }
    const auto end = myEndState();
    if (end != game::GameEnd::None) {
        // UI_ENG.R16 banners: frames with "MISSION ACCOMPLISHED" / "MISSION FAILED".
        const int frame = end == game::GameEnd::Won ? kWonBannerFrame : kLostBannerFrame;
        if (const auto* sp = uiSprites_->get(frame, -1)) {
            const float sc = classic ? cam_.zoom : 3 * ppp_;
            const SDL_FRect dst{viewW_ / 2.0f - sp->width * sc / 2, viewH / 3.0f, sp->width * sc, sp->height * sc};
            SDL_RenderTexture(r_, sp->texture, nullptr, &dst);
        } else {
            const char* msg = end == game::GameEnd::Won ? "MISSION ACCOMPLISHED" : "MISSION FAILED";
            text_->draw(msg, viewW_ / 2.0f - text_->width(msg, 3 * ppp_) / 2, viewH / 3.0f, render::Colour{255, 200, 90, 255}, 3 * ppp_);
        }
    }
    if (!classic && !paused_ && end == game::GameEnd::None && cursorMode_ >= 2 && cursorMode_ <= 5) {
        // Subtle pulsing viewport edge accent for active click modes (Repair, Sell, TargetWeapon).
        const Uint64 modeNow = SDL_GetTicks();
        const float pulse = 0.5f + 0.5f * std::sin(float(modeNow) * (cursorMode_ >= 4 ? 0.011f : 0.007f));
        const render::Colour mc = cursorMode_ == 2 ? render::Colour{90, 235, 165, 255}
                                : cursorMode_ == 3 ? render::Colour{255, 185, 64, 255}
                                                   : render::Colour{255, 76, 56, 255};
        const float topY = phone_ && hud_ ? hud_->barBottom() : (command_ ? command_->topBarH() : 0.0f);
        const float edgeT = std::max(2.0f, 3.0f * ppp_);
        const float glowT = std::max(6.0f, 10.0f * ppp_);
        const Uint8 rimA = Uint8(std::clamp(int((0.45f + 0.45f * pulse) * 210.0f), 0, 210));
        const Uint8 softA = Uint8(std::clamp(int((0.25f + 0.35f * pulse) * 75.0f), 0, 75));
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        auto drawEdgeBand = [&](float t, Uint8 a) {
            SDL_SetRenderDrawColor(r_, mc.r, mc.g, mc.b, a);
            const SDL_FRect edges[4] = {
                {0.0f, topY, float(viewW_), t},
                {0.0f, float(viewH_) - t, float(viewW_), t},
                {0.0f, topY + t, t, std::max(0.0f, float(viewH_) - topY - 2.0f * t)},
                {float(viewW_) - t, topY + t, t, std::max(0.0f, float(viewH_) - topY - 2.0f * t)},
            };
            SDL_RenderFillRects(r_, edges, 4);
        };
        drawEdgeBand(glowT, softA);
        drawEdgeBand(edgeT, rimA);
    }
    SDL_SetRenderClipRect(r_, nullptr);
    if (classic) {
        SDL_SetRenderViewport(r_, nullptr);
        std::vector<std::string> lines;  // the original keeps at most 5 message slots
        for (std::size_t i = messageLog_.size() > 5 ? messageLog_.size() - 5 : 0; i < messageLog_.size(); ++i)
            lines.push_back(messageLog_[i].text);
        // The repair/sell modes show as mouse cursors (cursorAt), not as a marker.
        classic_->extendedQueue = ruleExtendedQueue();
        classic_->navigateWithoutRadar = minimapNavigate();  // Minimap without radar
        // Game__MainLoopFrame: no tooltips while a page (pause menu, cheats) is open.
        classic_->tooltips = !paused_ && end == game::GameEnd::None;
        classic_->shroudShown = mapRenderer_->showShroud;
        classic_->skirmish = data_->start.skirmish;
        classic_->alarm = radarAlarm_;
        classic_->upgradePulse = upgradePulse();
        classic_->draw(world, playerSide_, cam.x, cam.y, lines, 0, rawMouseX_, rawMouseY_);
        if (classicTarget_) {
            SDL_SetRenderTarget(r_, render::screenTarget());  // the window, or the EDR canvas (render/hdr.hpp)
            SDL_SetRenderViewport(r_, nullptr);
            SDL_SetRenderClipRect(r_, nullptr);
            SDL_SetRenderDrawColor(r_, 0, 0, 0, 255);
            SDL_RenderClear(r_);
            // Whole multiples: nearest; other factors: pixel-art filtering (sharp, even pixels);
            // smaller than the game resolution: linear.
            const float s = present_.w / float(gameW_);
            SDL_SetTextureScaleMode(classicTarget_, s < 1.0f    ? SDL_SCALEMODE_LINEAR
                                                    : s == std::floor(s) ? SDL_SCALEMODE_NEAREST
                                                                         : SDL_SCALEMODE_PIXELART);
            // Screen shake (0x42f800 called with gScreenShakeOffset): the whole frame is copied
            // shifted vertically by -2..2 game pixels; the exposed rows stay black.
            const int o = std::clamp(world.screenShakeOffset(), -gameH_ + 1, gameH_ - 1);
            if (o == 0) {
                SDL_RenderTexture(r_, classicTarget_, nullptr, &present_);
            } else {
                const float k = present_.h / float(gameH_);
                const SDL_FRect src{0, float(o < 0 ? -o : 0), float(gameW_), float(gameH_ - std::abs(o))};
                const SDL_FRect dst{present_.x, present_.y + (o > 0 ? o * k : 0.0f), present_.w,
                                    (gameH_ - std::abs(o)) * k};
                SDL_RenderTexture(r_, classicTarget_, &src, &dst);
            }
        }
        if (tacticalPaused_ && !paused_) {  // Original look: the same mark over the battlefield's top
            const SDL_Rect bf = battlefieldRect();
            const float k = gameW_ > 0 ? present_.w / float(gameW_) : 1.0f;
            drawTacticalPauseMark(bf.x + bf.w / 2.0f, bf.y + 24 * k, std::max(1.0f, k * 0.5f));
        }
        if (paused_) drawPauseMenu(ui);
        else if (end != game::GameEnd::None) drawEndPrompt(ui);
        return;
    }

    // Enhanced in-game UI (docs/enhanced-graphics.md "In-game UI"): the right-hand column (minimap,
    // command buttons, production panel) and the top readouts.
    skin_->setHouse(world.sides()[playerSide_].house);
    render::setUiLanguage(settings_.languageText.empty() ? settings_.language : settings_.languageText);
    if (phone_) {
        renderPhoneUi(world);
        drawToast();
        if (tacticalPaused_ && !paused_)
            drawTacticalPauseMark(safe_.x + safe_.w / 2, hud_->barBottom() + 8 * ppp_, skin_->ts());
        if (paused_) drawPauseMenu(ui);
        else if (end != game::GameEnd::None) drawEndPrompt(ui);
        return;
    }
    command_->updateArmy(world, playerSide_);
    command_->setUpgradePulse(upgradePulse());
    command_->drawBlock(world, playerSide_, cursorMode_, sidebar_->upgradesShown(), sidebar_->starportShown(), keyContext(), mouseX_,
                        mouseY_);
    command_->drawArmy(world, playerSide_, *iconSprites_, mouseX_, mouseY_);
    // The radar follows the original's rule (outpost and power >= 100 %, World::radarActive);
    // off: a "radar offline" screen fading in over 64 frames (the original fades its house logo
    // in, FUN_00425fa0).
    const bool radarNow = radarOn();
    const Uint64 radarMs = SDL_GetTicks();
    if (prevRadarOn_ == 0 && radarNow) radarBootMs_ = radarMs;
    prevRadarOn_ = radarNow ? 1 : 0;
    if (minimapLive()) {
        // Minimap without radar: Navigate (not original, like the PS1 version): with the radar off a black
        // box with only the camera rectangle - nothing revealed; clicks move the camera only.
        radarFade_ = 0;
        minimap_->rebuild(world, playerSide_, !world.radarActive(playerSide_));
        skin_->fill(minimapArea_, render::Colour{4, 4, 4, 255});
        std::vector<SDL_FPoint> footprint;
        minimap_->setHold(minimapDrag_);  // (zoomed: the window stays still under a dragging cursor)
        minimap_->draw(minimapArea_, cam_, viewW_, viewH, 1.0f, true, viewFootprint3D(footprint) ? &footprint : nullptr);
        if (radarNow) {  // (zoomed minimap: the whole map's rectangle, clipped to the radar box)
            const SDL_FRect fit = minimap_->placement(minimapArea_);
            const SDL_Rect clip{int(fit.x), int(fit.y), int(std::ceil(fit.w)), int(std::ceil(fit.h))};
            SDL_SetRenderClipRect(r_, &clip);
            radarAlarm_.draw(r_, minimap_->mapRect(), world.width(), world.height());
            SDL_SetRenderClipRect(r_, nullptr);
        }
        // Minimap camera-jump reticle flash (300 ms snap-in at the clicked world point).
        if (minimapJumpMs_ > 0 && radarMs >= minimapJumpMs_ && radarMs - minimapJumpMs_ < 300 && world.width() > 0 && world.height() > 0) {
            const float u = float(radarMs - minimapJumpMs_) / 300.0f;
            const float ease = 1.0f - (1.0f - u) * (1.0f - u);
            const SDL_FRect mr = minimap_->mapRect();
            const SDL_FRect fit = minimap_->placement(minimapArea_);
            const float jx = mr.x + mr.w * (minimapJumpWx_ / (32.0f * float(world.width())));
            const float jy = mr.y + mr.h * (minimapJumpWy_ / (32.0f * float(world.height())));
            const float rad = skin_->px(13.0f - 8.0f * ease);
            const float arm = skin_->px(4.0f);
            const SDL_Rect clip{int(fit.x), int(fit.y), int(std::ceil(fit.w)), int(std::ceil(fit.h))};
            SDL_SetRenderClipRect(r_, &clip);
            SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(r_, 255, 236, 165, Uint8(std::clamp(int((1.0f - u) * 245.0f), 0, 245)));
            const float xs[2] = {jx - rad, jx + rad}, ys[2] = {jy - rad, jy + rad};
            for (float cx : xs)
                for (float cy : ys) {
                    const float sx = cx < jx ? 1.0f : -1.0f, sy = cy < jy ? 1.0f : -1.0f;
                    SDL_RenderLine(r_, cx, cy, cx + sx * arm, cy);
                    SDL_RenderLine(r_, cx, cy, cx, cy + sy * arm);
                }
            SDL_SetRenderClipRect(r_, nullptr);
        }
        // Holographic radar boot-up scanline sweep when radar comes online (~380 ms).
        if (radarNow && radarBootMs_ > 0 && radarMs >= radarBootMs_ && radarMs - radarBootMs_ < 380) {
            const float u = float(radarMs - radarBootMs_) / 380.0f;
            const float ease = 1.0f - (1.0f - u) * (1.0f - u);
            const float scanY = minimapArea_.y + minimapArea_.h * ease;
            const float belowH = std::max(0.0f, minimapArea_.y + minimapArea_.h - scanY);
            if (belowH > 0.5f) {
                skin_->fill({minimapArea_.x, scanY, minimapArea_.w, belowH},
                            render::Colour{6, 14, 10, Uint8(std::clamp(int((1.0f - u) * 190.0f), 0, 190))});
            }
            const float beamH = std::max(2.0f, skin_->px(2.5f));
            skin_->fill({minimapArea_.x, std::max(minimapArea_.y, scanY - beamH * 0.5f), minimapArea_.w, beamH},
                        render::Colour{145, 255, 175, Uint8(std::clamp(int((1.0f - u) * 240.0f), 0, 240))});
            skin_->outline(minimapArea_, render::Colour{130, 255, 165, Uint8(std::clamp(int((1.0f - u) * 220.0f), 0, 220))},
                           std::max(1.0f, skin_->px(1.2f)));
        }
        if (minimap_->zoom() > 1.0f && skin_) {  // the zoom factor in the radar's corner
            const std::string z = "x" + std::to_string(int(minimap_->zoom()));
            const float ts = skin_->ts() * 0.8f, tw = skin_->textW(z, ts, true), th = skin_->textH(ts);
            const SDL_FRect fit = minimap_->placement(minimapArea_);
            const SDL_FRect bg{std::round(fit.x + fit.w - tw - skin_->px(5)), std::round(fit.y + skin_->px(2)), std::round(tw + skin_->px(4)), std::round(th)};
            skin_->fill(bg, render::Colour{0, 0, 0, 170});
            skin_->label(z, bg.x + skin_->px(2), bg.y, render::UiSkin::kGold, ts, true);
        }
    } else {
        if (radarFade_ == 0) radarFade_ = 1;
        skin_->radarOff(minimapArea_, float(std::min(radarFade_, 64)) / 64.0f, render::tr("RADAR OFFLINE"));
        if (radarFade_ < 0x41) ++radarFade_;
    }
    sidebar_->extendedQueue = ruleExtendedQueue();
    sidebar_->incomePerMin = command_->incomePerMin();
    const float blockBottom = command_->blockBottom();
    sidebar_->draw(SDL_FRect{float(viewW_), blockBottom, float(outW_ - viewW_), float(outH_) - blockBottom}, world, playerSide_,
                   mouseX_, mouseY_);
    drawControlGroups();
    drawIdleHarvesterBadge(world);
    drawSpecialStatusPill(world);
    drawIdleArmyBadge(world);
    drawAlertLog();
    drawToast();
    command_->drawTopBar(world, playerSide_, mouseX_, mouseY_);
    if (tacticalPaused_ && !paused_) {  // below the classic view's caption
        drawTacticalPauseMark(viewW_ / 2.0f, command_->topBarH() + skin_->px(peek ? 26 : 8), skin_->ts());
    } else if (!paused_ && !tacticalWasPaused_ && tacticalToggleMs_ > 0) {
        // Brief crisp green-gold edge flash (~280 ms) when resuming from tactical pause.
        const Uint64 resNow = SDL_GetTicks();
        if (resNow >= tacticalToggleMs_ && resNow - tacticalToggleMs_ < 280) {
            const float u = float(resNow - tacticalToggleMs_) / 280.0f;
            const Uint8 a = Uint8(std::clamp(int((1.0f - u) * (1.0f - u) * 185.0f), 0, 185));
            const float topY = command_->topBarH();
            const float t = std::max(2.0f, skin_->px(2.5f));
            const render::Colour rc{135, 245, 155, a};
            skin_->fill({0, topY, float(viewW_), t}, rc);
            skin_->fill({0, float(viewH_) - t, float(viewW_), t}, rc);
            skin_->fill({0, topY + t, t, std::max(0.0f, float(viewH_) - topY - 2.0f * t)}, rc);
            skin_->fill({float(viewW_) - t, topY + t, t, std::max(0.0f, float(viewH_) - topY - 2.0f * t)}, rc);
        }
    }
    // Hover tooltips (panel icons / buttons); not over menus.
    if (!paused_ && end == game::GameEnd::None) {
        const SDL_FPoint pointer{mouseX_, mouseY_};
        if (!touchInput_ && SDL_PointInRectFloat(&pointer, &minimapArea_)) {
            skin_->tooltip({{shortcutLabel(KeyAction::CentreBase, keyContext()) + "  " + render::tr("Centre on base"), render::UiSkin::kSand}},
                           mouseX_, mouseY_, float(outW_), float(outH_));
        } else if (const int type = command_->armyTypeAt(mouseX_, mouseY_); type >= 0) {
            skin_->tooltip({{sidebar_->unitName(world, type), render::UiSkin::kGold},
                            {render::tr("Click to select only this type"), render::UiSkin::kSand},
                            {render::tr("Double-click to centre on a unit"), render::UiSkin::kSand}},
                           mouseX_, mouseY_, float(outW_), float(outH_));
        } else if (sidebar_->contains(mouseX_, mouseY_)) {
            sidebar_->drawTooltip(mouseX_, mouseY_, world, playerSide_, float(outW_), float(outH_));
        } else if (auto tip = command_->tooltipAt(mouseX_, mouseY_, world, playerSide_, keyContext()); !tip.empty()) {
            skin_->tooltip(tip, mouseX_, mouseY_, float(outW_), float(outH_));
        } else if (!touchInput_ && !leftDown_ && !dragging_ && !middleDrag_ && !touchPlacing() && cursorMode_ == 0 &&
                   mouseX_ >= 0 && mouseY_ >= 0 && mouseY_ < viewH_ && !overUi(mouseX_, mouseY_)) {
            float wx, wy;
            screenToWorld(mouseX_, mouseY_, wx, wy);
            const int tx = int(std::floor(wx / 32)), ty = int(std::floor(wy / 32));
            int side, index;
            if (world.inBounds(tx, ty) && !world.outsideSight(tx, ty) && (!mapRenderer_->showShroud || (world.shroudOf(world.viewSide(), tx, ty) & 0xF) != 1)) {
                std::vector<render::UiSkin::TipLine> lines;
                auto hint = [&](KeyAction key, const char* text) {
                    lines.push_back({shortcutLabel(key, keyContext()) + "  " + render::tr(text), render::UiSkin::kSand});
                };
                auto waypointHint = [&] {
                    lines.push_back({render::tr(originalControls() ? "Shift + left click: add waypoint" : "Shift + right click: add waypoint"),
                                     render::UiSkin::kSand});
                };
                const auto* u = world.unitAt(int(wx), int(wy), side, index);
                if (u && (u->flags & game::unit_flags::kCloaked) && world.diplomacy(playerSide_, side) != 0) u = nullptr;
                auto health = [&](int current, unsigned maximum) {
                    if (maximum) lines.push_back({render::trf("HP %d / %u", current, maximum), render::UiSkin::kSand});
                };
                if (u && !(u->flags & game::unit_flags::kExcluded)) {
                    lines.push_back({sidebar_->unitName(world, u->type), render::UiSkin::kGold});
                    const auto& unitType = world.unitTemplate(*u);
                    if (u->health < int(unitType.hitPoints)) health(u->health, unitType.hitPoints);
                    if (unitType.specialBehavior == game::behaviour::kHarvester) {
                        if (side == playerSide_) {
                            const char* status = nullptr;
                            switch (u->state) {
                            case game::UnitState::MovingToHarvest: status = "Moving to spice"; break;
                            case game::UnitState::Harvesting: status = "Harvesting spice"; break;
                            case game::UnitState::MovingToRefinery:
                            case game::UnitState::EnteringRefinery: status = "Returning to refinery"; break;
                            case game::UnitState::UnloadingSpice: status = "Unloading spice"; break;
                            default: break;
                            }
                            if (status) lines.push_back({render::tr(status), render::UiSkin::kSand});
                            lines.push_back({render::trf("Cargo: %d%%", std::min(7, int(u->byte29)) * 100 / 7), render::UiSkin::kSand});
                        }
                    } else {
                        render::appendUnitStats(lines, world, u->type, false);
                    }
                    if (side == playerSide_ && u->selected) {
                        const int behavior = world.unitTemplate(*u).specialBehavior;
                        if (world.canDeploy(side, index)) {
                            if (behavior == game::behaviour::kMcv) hint(KeyAction::Deploy, "Deploy construction yard");
                            if (behavior == game::behaviour::kDevastator) hint(KeyAction::Deploy, "Self-destruct");
                        }
                        hint(KeyAction::Stop, "Stop");
                        hint(KeyAction::Scatter, "Scatter");
                        if (ruleAttackMove()) hint(KeyAction::AttackMove, "Attack-move");
                        waypointHint();
                    }
                } else if (const auto* b = world.buildingAt(tx, ty, side, index)) {
                    lines.push_back({sidebar_->buildingName(world, b->type), render::UiSkin::kGold});
                    health(b->health, world.buildingTemplate(*b).hitPoints);
                    render::appendBuildingStats(lines, world, b->type);
                    if (side == playerSide_ && b->selected && world.canSetPrimary(*b))
                        hint(KeyAction::SetPrimary, "Make primary");
                } else if (placingType_ < 0 && !u && (SDL_GetModState() & SDL_KMOD_SHIFT) && anyUnitSelected()) {
                    waypointHint();
                }
                skin_->tooltip(lines, mouseX_, mouseY_, float(viewW_), float(viewH_));
            }
        }
    }

    if (paused_) drawPauseMenu(ui);
    else if (end != game::GameEnd::None) drawEndPrompt(ui);
}

Session::CursorChoice Session::cursorAt(float x, float y) {
    layout();
    CursorChoice c;
    const bool classic = classicUi();
    if (classic) {
        toGame(x, y);
        c.scale = present_.w > 0 ? present_.w / float(gameW_) : 1.0f;  // one game pixel
    } else {
        // Enhanced: the original cursor size in screen points (one original pixel per point,
        // like a system cursor), independent of the window size and the map zoom.
        SDL_Window* win = SDL_GetRenderWindow(r_);
        c.scale = win ? std::max(1.0f, SDL_GetWindowPixelDensity(win)) : 1.0f;
        c.hq = true;
    }
    game::World& world = *world_;
    if (paused_ || myEndState() != game::GameEnd::None) {  // menus / prompts: the pointer
        lastCursor_ = render::Cursor::Arrow;
        return c;
    }
    // While the left button is held on the battlefield (DAT_00516458) the cursor stays as it was.
    if (leftDown_) {
        c.id = lastCursor_;
        return c;
    }
    render::CursorQuery q;
    q.side = playerSide_;
    q.mode = placingType_ >= 0 || (cheatMenu_ && cheatMenu_->placing()) ? 1 : cursorMode_;
    q.modernControls = settings_.controls == Settings::Controls::Modern;
    q.shroud = mapRenderer_->showShroud;
    const SDL_Keymod mod = SDL_GetModState();
    q.ctrl = (mod & SDL_KMOD_CTRL) != 0;
    q.shift = (mod & SDL_KMOD_SHIFT) != 0;
    q.alt = (mod & SDL_KMOD_ALT) != 0;
    q.attackMove = attackMoveActive();
    float mx = x, my = y;
    if (classic) {
        q.overBattlefield = classic_->inBattlefield(x, y);
        my -= float(mapTop_);
        int wx = 0, wy = 0;
        if (!q.overBattlefield) q.overRadar = radarOn() && classic_->radarToWorld(x, y, world, playerSide_, wx, wy);
    } else {
        q.overBattlefield = x >= 0 && y >= 0 && x < viewW_ && y < viewH_ && !overUi(x, y);
        // The minimap stands for the original radar: the small radar-move ring while units are
        // selected and a click / right click there sends them (0x4433a0 off the battlefield: id 6).
        float mwx = 0, mwy = 0;
        if (!q.overBattlefield) q.overRadar = radarOn() && minimapPoint(x, y, mwx, mwy);  // (Navigate: the arrow)
    }
    if (q.overBattlefield) {
        float wx = 0, wy = 0;
        screenToWorld(mx, my, wx, wy);
        q.worldX = int(wx);
        q.worldY = int(wy);
    }
    c.id = render::pickCursor(world, q);
    if (q.mode == 0) c.id = render::scrollCursor(c.id, scrollDx_, scrollDy_, scrollBlockedX_, scrollBlockedY_);
    lastCursor_ = c.id;
    return c;
}

void Session::drawEndPrompt(Ui& ui) {
    if (endMovie_ == EndMovie::Waiting) {  // Cutscenes: Together: the result waits for every human's movie
        drawEndWaiting(ui);
        return;
    }
    Ui::ModernScope modern(ui);
    const Uint64 now = SDL_GetTicks();
    if (!endSeenAt_) endSeenAt_ = now;
    if (now - endSeenAt_ < 1500) {
        ui.takeBack();
        ui.takeActivate();
        return;
    }
    // Game__MainLoopFrame 0x448550: a lost skirmish asks REPLAY_MISSION (Replay.uil) over the
    // battlefield: Yes restarts, No leaves (LOADMISSION -> the result page).
    if (classicUi() && data_->start.skirmish && myEndState() == game::GameEnd::Lost) {
        ensurePages(ui);
        if (!replayShown_) {
            replayShown_ = true;
            pages_->openReplayPrompt();
        }
        const InGameAction a = pages_->frame();
        if (a.kind == InGameAction::Restart) restart();
        else if (a.kind == InGameAction::Abort || a.kind == InGameAction::Resume) result_ = SessionResult::QuitToMenu;
        return;
    }
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    const float s = ui.textScale;
    const std::string msg = render::tr("Click or press Enter to return to the menu");
    const float promptW = ui.textWidth(msg, s) + 40;
    const float promptH = ui.textHeight(s) + 18;
    const float elapsed = float(now - endSeenAt_ - 1500);
    const float cardIn = std::clamp(elapsed / 220.0f, 0.0f, 1.0f);
    const float cardEase = 1.0f - (1.0f - cardIn) * (1.0f - cardIn);
    const float slideY = (1.0f - cardEase) * 12.0f * ppp_;

    if (!classicUi() && world_ && playerSide_ >= 0 && playerSide_ < game::kMaxSides) {
        const game::ScoreInput sc = scoreInput();
        const auto& mine = sc.sides[std::size_t(playerSide_)];
        int enemyUnitsKilled = 0, enemyBldKilled = 0, enemySpice = 0;
        for (int i = 0; i < game::kMaxSides; ++i) {
            if (i == playerSide_ || !sc.sides[std::size_t(i)].participates) continue;
            enemyUnitsKilled += sc.sides[std::size_t(i)].unitsKilled;
            enemyBldKilled += sc.sides[std::size_t(i)].buildingsKilled;
            enemySpice += sc.sides[std::size_t(i)].spiceHarvested;
        }
        struct StatRow {
            const char* label;
            int myVal;
            int otherVal;
            Colour barCol;
        };
        const StatRow rows[4] = {
            {"Spice harvested", mine.spiceHarvested, enemySpice, Colour{240, 185, 72, 255}},
            {"Units destroyed", mine.unitsKilled, enemyUnitsKilled, Colour{110, 225, 130, 255}},
            {"Buildings destroyed", mine.buildingsKilled, enemyBldKilled, Colour{100, 195, 245, 255}},
            {"Units lost", mine.unitsLost, mine.unitsKilled, Colour{235, 105, 85, 255}},
        };
        const float pad = std::round(14.0f * ppp_);
        const float rowH = std::round(ui.textHeight(s) + 14.0f * ppp_);
        const float cardW = std::min(float(viewW_) - 24.0f * ppp_, std::max(promptW, 380.0f * ppp_));
        const float cardH = pad * 2.0f + 4.0f * rowH + promptH + 10.0f * ppp_;
        const float topY = std::min(viewH_ / 3.0f + 31 * 3 + 16.0f * ppp_,
                                    std::max(pad, float(viewH_) - cardH - pad));
        const SDL_FRect card{std::round(viewW_ / 2.0f - cardW / 2.0f), std::round(topY + slideY), cardW, cardH};
        ui.panel(card);
        const Colour ac = skin_ ? skin_->accent() : Colour{220, 175, 85, 255};
        ui.fill({card.x, card.y, card.w, std::max(2.0f, 2.0f * ppp_)},
                Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(cardEase * 235.0f), 0, 235))});
        float ry = card.y + pad;
        for (int i = 0; i < 4; ++i) {
            const float rowStart = float(i) * 140.0f;
            const float rt = std::clamp((elapsed - rowStart) / 520.0f, 0.0f, 1.0f);
            const float rease = 1.0f - (1.0f - rt) * (1.0f - rt) * (1.0f - rt);
            const float rowAlpha = std::clamp((elapsed - rowStart) / 180.0f, 0.0f, 1.0f);
            const Uint8 a = Uint8(std::clamp(int(rowAlpha * 255.0f), 0, 255));
            const int shownVal = int(std::lround(double(rows[i].myVal) * double(rease)));
            const std::string valStr = std::to_string(shownVal);
            ui.text(render::tr(rows[i].label), card.x + pad, ry, Colour{230, 215, 185, a}, s * 0.92f, Align::Left);
            ui.text(valStr, card.x + card.w - pad, ry, Colour{255, 232, 165, a}, s * 0.95f, Align::Right);
            const float barY = ry + ui.textHeight(s * 0.95f) + 3.0f * ppp_;
            const float barW = card.w - 2.0f * pad;
            const float barH = std::max(3.0f, 4.0f * ppp_);
            const int denom = std::max(1, std::max(rows[i].myVal, rows[i].otherVal));
            const float frac = std::clamp(float(rows[i].myVal) / float(denom), 0.0f, 1.0f) * rease;
            ui.fill({card.x + pad, barY, barW, barH}, Colour{18, 14, 10, Uint8(std::clamp(int(rowAlpha * 200.0f), 0, 200))});
            if (frac > 0.002f) {
                ui.fill({card.x + pad, barY, std::round(barW * frac), barH},
                        Colour{rows[i].barCol.r, rows[i].barCol.g, rows[i].barCol.b, a});
            }
            ry += rowH;
        }
        const float pulse = 0.65f + 0.35f * std::sin(now / 300.0f);
        ui.text(msg, card.x + card.w / 2.0f, card.y + card.h - pad - ui.textHeight(s),
                Colour{255, 226, 170, static_cast<unsigned char>(255 * pulse * cardEase)}, s, Align::Centre);
    } else {
        const SDL_FRect box{viewW_ / 2.0f - promptW / 2, viewH_ / 3.0f + 31 * 3 + 30 + slideY, promptW, promptH};
        ui.panel(box);
        const float pulse = 0.65f + 0.35f * std::sin(now / 300.0f);
        ui.text(msg, box.x + promptW / 2, box.y + 9, Colour{255, 226, 170, static_cast<unsigned char>(255 * pulse)}, s, Align::Centre);
    }
    if (ui.clicked() || ui.takeActivate() || ui.takeBack()) result_ = SessionResult::QuitToMenu;
}

void Session::openCheats(bool fromPause) {
    if (!cheatMenu_) cheatMenu_ = std::make_unique<CheatMenu>(data_->templates, &data_->colours);
    cheatMenu_->setViewFlags(&mapRenderer_->showMarkers, &mapRenderer_->showShroud);
    cheatMenu_->open(*world_, playerSide_);
    cheatMenu_->setTicksPerSecond(ruleTicksPerSecond());
    cheatsFromPause_ = fromPause;
    cheatsOpen_ = true;
    setPaused(true);
}

void Session::drawCheats(Ui& ui) {
    switch (cheatMenu_->frame(ui, *world_, playerSide_, sprites_.get(), outW_, outH_)) {
    case CheatMenu::Result::None: break;
    case CheatMenu::Result::Close:
        cheatsOpen_ = false;
        if (cheatsFromPause_) pauseOpened_ = true;
        else setPaused(false);
        break;
    case CheatMenu::Result::Place:
        cheatsOpen_ = false;
        placingType_ = -1;
        cursorMode_ = 0;
        setPaused(false);
        break;
    }
}

void Session::drawPauseMenu(Ui& ui) {
    // Our own pages (Enhanced pause menu / options / slots, the cheat menu in any mode) use the
    // TrueType UI font; Graphics: Original draws the original .uil pages with the bitmap font.
    Ui::ModernScope modern(ui, !classicUi() || net_ || (cheatsOpen_ && cheatMenu_));
    if (cheatsOpen_ && cheatMenu_) { drawCheats(ui); return; }
    if (classicUi() && !net_) { drawOriginalMenu(ui); return; }
    if (pauseOpened_) {
        ui.resetFocus(0);
        pauseOpened_ = false;
        pauseOpenMs_ = SDL_GetTicks();
    }
    if (pauseOptions_ && liveAdjust_) { drawLiveAdjust(ui); return; }  // undimmed: the picture is what it adjusts
    const Uint64 pNow = SDL_GetTicks();
    const float pIn = (pauseOpenMs_ > 0 && pNow >= pauseOpenMs_)
                          ? std::clamp(float(pNow - pauseOpenMs_) / 150.0f, 0.0f, 1.0f)
                          : 1.0f;
    const float pEase = 1.0f - (1.0f - pIn) * (1.0f - pIn);
    ui.fill(SDL_FRect{0, 0, float(outW_), float(outH_)},
            Colour{0, 0, 0, static_cast<unsigned char>(std::clamp(int(150.0f * pEase), 0, 150))});
    if (pauseOptions_) { drawPauseOptions(ui); return; }
    if (pauseSlots_) { drawPauseSlots(ui); return; }
    if (pauseBriefing_) { drawPauseBriefing(ui); return; }
    if (net_ && net_->session) { drawNetPauseMenu(ui); return; }  // a network game: its own Esc menu (session_net.cpp)
    const float s = Ui::bodyScaleFor(outW_, outH_);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    const bool briefing = hasBriefing();  // campaign / custom missions (not skirmish: INGAME_SKIRMISH)
    const int kRows = 7 + (ruleCheats() ? 1 : 0) + (briefing ? 1 : 0);
    const float gap = 10 * s;
    // Short windows (phones in landscape): Resume across, the other buttons in two columns, so
    // they stay touch-sized instead of shrinking to thin strips.
    const bool twoCols = (outH_ - 150 * s - (kRows - 1) * gap) / kRows < 32 * s && outW_ >= 560 * s;
    const int lines = twoCols ? 1 + kRows / 2 : kRows;
    const float w = twoCols ? std::min(620 * s, outW_ - 20.0f) : 360 * s;
    const float top = twoCols ? 80 * s : 110 * s;
    const float bh = std::min(44 * s, (outH_ - top - 40 * s - (lines - 1) * gap) / lines);
    const std::string title = data_->start.title.empty() ? data_->start.map : data_->start.title;
    const float h = top + lines * bh + (lines - 1) * gap + 24 * s;
    const float slideY = (1.0f - pEase) * 8.0f * s;
    const SDL_FRect box{std::round(outW_ / 2.0f - w / 2), std::round(outH_ / 2.0f - h / 2 + slideY), w, h};
    ui.panel(box);
    const Colour ac = skin_ ? skin_->accent() : Colour{230, 180, 90, 255};
    const float accentW = std::round(box.w * (0.3f + 0.7f * pEase));
    ui.fill({std::round(box.x + (box.w - accentW) * 0.5f), box.y, accentW, std::max(2.0f, 2.0f * s)},
            Colour{ac.r, ac.g, ac.b, static_cast<unsigned char>(std::clamp(int(230.0f * pEase), 0, 230))});
    const float ts = ui.textScale + 1;
    ui.text(render::tr("PAUSED"), box.x + w / 2, box.y + 18 * s, theme::kTitle, ts, Align::Centre);
    ui.text(ui.ellipsize(title, w - 30 * s, s), box.x + w / 2, box.y + 22 * s + ui.textHeight(ts) + 6 * s, theme::kDim, s,
            Align::Centre);
    float y = box.y + top;
    const SDL_FRect b{box.x + 24 * s, y, w - 48 * s, bh};
    auto row = [&](int i) {
        if (!twoCols || i == 0) return SDL_FRect{b.x, y + i * (bh + gap), b.w, bh};
        const float cw = (b.w - gap) / 2;
        return SDL_FRect{b.x + ((i - 1) % 2) * (cw + gap), y + (1 + (i - 1) / 2) * (bh + gap), cw, bh};
    };
    if (ui.takeBack()) { setPaused(false); return; }
    if (ui.button(row(0), render::tr("Resume"), ButtonStyle::Primary)) setPaused(false);
    if (ui.button(row(1), render::tr("Options"))) { pauseOptions_ = true; ui.resetFocus(0); }
    // The original's in-game menu has a Briefing button (INGAME -> RECAP; not in INGAME_SKIRMISH).
    const int o = briefing ? 1 : 0;
    if (briefing && ui.button(row(2), render::tr("Mission briefing"))) { openBriefing(); ui.resetFocus(0); }
    // The original's in-game menu offers Save / Load as well (UISaveGame FUN_00474e20).
    const bool canSave = myEndState() == game::GameEnd::None && !savesDir().empty();
    if (ui.button(row(2 + o), render::tr("Save game"), ButtonStyle::Normal, canSave)) { openSlots(true); ui.resetFocus(0); }
    if (ui.button(row(3 + o), render::tr("Load game"))) { openSlots(false); ui.resetFocus(0); }
    if (ui.button(row(4 + o), render::tr("Restart mission"))) restart();
    if (ui.button(row(5 + o), render::tr("Quit to main menu"))) result_ = SessionResult::QuitToMenu;
    if (ui.button(row(6 + o), render::tr("Quit game"))) result_ = SessionResult::QuitApp;
    if (ruleCheats() &&
        ui.button(row(7 + o), render::tr("Cheats"), ButtonStyle::Subtle, myEndState() == game::GameEnd::None))
        openCheats(true);
}

void Session::openSlots(bool saving) {
    pauseSlots_ = saving ? 1 : 2;
    pauseOptions_ = false;
    slots_ = listSaveSlots();
    slotStatus_.clear();
    slotScroll_ = 0;
    // Saving: the first empty slot (else the oldest); loading: the newest save.
    slotSel_ = 0;
    std::int64_t best = saving ? INT64_MAX : INT64_MIN;
    bool foundEmpty = false;
    for (const SaveSlot& sl : slots_) {
        if (saving && !sl.used && !foundEmpty) { slotSel_ = sl.index; foundEmpty = true; }
        if (!sl.valid || foundEmpty) continue;
        if (saving ? sl.meta.savedAt < best : sl.meta.savedAt > best) { best = sl.meta.savedAt; slotSel_ = sl.index; }
    }
}

// Save / load slot page of the pause menu.
void Session::drawPauseSlots(Ui& ui) {
    const bool saving = pauseSlots_ == 1;
    const float s = Ui::bodyScaleFor(outW_, outH_);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    ui.bodyScale = ui.textScale;
    const float w = std::min(620 * s, outW_ - 20.0f), bh = 40 * s;
    const float rowH = std::round(ui.textHeight(ui.bodyScale) + 10 * ui.bodyScale);  // Ui::list row height
    const float listH = std::min(kSaveSlots * rowH + 8 * s, outH_ - 220 * s);
    const float h = 80 * s + listH + 16 * s + ui.textHeight(ui.textScale) + 16 * s + bh + 24 * s;
    const SDL_FRect box{std::round(outW_ / 2.0f - w / 2), std::round(outH_ / 2.0f - h / 2), w, h};
    ui.panel(box);
    const float ts = ui.textScale + 1;
    ui.text(render::tr(saving ? "SAVE GAME" : "LOAD GAME"), box.x + w / 2, box.y + 18 * s, theme::kTitle, ts, Align::Centre);
    std::vector<ListRow> rows;
    for (const SaveSlot& sl : slots_) rows.push_back({slotTitle(sl, true),
                        sl.used && !sl.valid
                            ? std::string(render::tr(sl.error.find("version") != std::string::npos ? "incompatible version"
                                                                                                    : "unreadable"))
                            : slotDetail(sl),
                        saving || sl.valid});
    const SDL_FRect listR{box.x + 20 * s, box.y + 80 * s, w - 40 * s, listH};
    const int activated = ui.list(listR, rows, slotSel_, slotScroll_);
    const bool selValid = slotSel_ >= 0 && slotSel_ < int(slots_.size());
    const SaveSlot* sel = selValid ? &slots_[slotSel_] : nullptr;
    const float statusY = listR.y + listR.h + 12 * s;
    if (!slotStatus_.empty())
        ui.text(ui.ellipsize(slotStatus_, w - 40 * s, ui.textScale), box.x + w / 2, statusY, theme::kAccent, ui.textScale,
                Align::Centre);
    else if (saving && sel && sel->used)
        ui.text(render::tr("This overwrites the selected save"), box.x + w / 2, statusY, theme::kDim, ui.textScale, Align::Centre);
    const float by = statusY + ui.textHeight(ui.textScale) + 16 * s;
    const bool back = ui.button(SDL_FRect{box.x + 20 * s, by, 180 * s, bh}, render::tr("Back"));
    const bool canAct = sel && (saving || sel->valid);
    const char* label = render::tr(saving ? (sel && sel->used ? "Overwrite" : "Save") : "Load");
    const bool act = ui.button(SDL_FRect{box.x + w - 200 * s, by, 180 * s, bh}, label, ButtonStyle::Primary, canAct) ||
                     (activated >= 0 && canAct);
    if (back || ui.takeBack()) {
        pauseSlots_ = 0;
        ui.resetFocus((saving ? 2 : 3) + (hasBriefing() ? 1 : 0));
        return;
    }
    if (!act) return;
    if (saving) {
        std::string err;
        if (saveToSlot(slotSel_, err)) {
            slots_ = listSaveSlots();
            slotStatus_ = render::trf("Saved to slot %d", slotSel_ + 1);
        } else {
            slotStatus_ = std::string(render::tr("Save failed:")) + " " + render::tr(err);
        }
    } else {
        loadSlot_ = slotSel_;
        result_ = SessionResult::LoadGame;
    }
}

void Session::openBriefing() {
    pauseBriefing_ = true;
    pauseOptions_ = false;
    pauseSlots_ = 0;
    briefingScroll_ = 0;
}

// Mission briefing page of the Enhanced pause menu (the original's RECAP page, in our style):
// the mission title, the briefing text (wrapped, scrolls by wheel / drag / scroll bar / Up-Down).
void Session::drawPauseBriefing(Ui& ui) {
    buildBriefing();
    const float s = Ui::bodyScaleFor(outW_, outH_);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    ui.bodyScale = ui.textScale;
    const float w = std::min(680 * s, outW_ - 20.0f), bh = 40 * s, pad = 20 * s;
    const float h = std::min(560 * s, outH_ - 20.0f);
    const SDL_FRect box{std::round(outW_ / 2.0f - w / 2), std::round(outH_ / 2.0f - h / 2), w, h};
    ui.panel(box);
    const float ts = ui.textScale + 1;
    ui.text(render::tr("MISSION BRIEFING"), box.x + w / 2, box.y + 14 * s, theme::kAccent, ui.textScale, Align::Centre);
    float y = box.y + 14 * s + ui.textHeight(ui.textScale) + 6 * s;
    const std::string title = uiUtf8(data_->start.title.empty() ? data_->start.map : data_->start.title);
    ui.text(ui.ellipsize(title, w - 2 * pad, ts), box.x + w / 2, y, theme::kTitle, ts, Align::Centre);
    y += ui.textHeight(ts) + 4 * s;
    if (!briefingHeading_.empty() && title.find(briefingHeading_) == std::string::npos) {
        ui.text(ui.ellipsize(briefingHeading_, w - 2 * pad, ui.textScale), box.x + w / 2, y, theme::kDim, ui.textScale,
                Align::Centre);
        y += ui.textHeight(ui.textScale) + 4 * s;
    }
    y += 6 * s;
    ui.fill({box.x + pad, y, w - 2 * pad, 1}, Colour{theme::kEdge.r, theme::kEdge.g, theme::kEdge.b, 180});
    y += 10 * s;
    const float bottom = box.y + h - bh - 2 * pad;
    const SDL_FRect view{box.x + pad, y, w - 2 * pad - 10 * s, std::max(20.f, bottom - y)};
    const std::string txt = briefingText_.empty() ? std::string(render::tr("(No briefing text.)")) : briefingText_;
    const float scale = ui.bodyScale;
    const float textH = ui.wrapped(txt, {view.x, view.y, view.w, 1e6f}, theme::kText, scale, 0, false) + 6 * s;
    briefingScroll_ += float(ui.vertical()) * (ui.textHeight(scale) + 2) * 2;  // Up / Down (Back is the only widget)
    // (wheel, drag / flick, scroll bar via the scroll area; Ui::wrapped clips to the view itself)
    ui.beginScroll(view, briefingScroll_, textH, std::max(4.0f, 5 * s));
    ui.wrapped(txt, view, theme::kText, scale, briefingScroll_);
    ui.endScroll();
    const SDL_FRect back{box.x + w / 2 - 100 * s, box.y + h - bh - pad, 200 * s, bh};
    if (briefingScroll_ + view.h < textH - 1 && box.x + w - pad - ui.textWidth(render::tr("(scroll for more)"), ui.textScale) >
                                                    back.x + back.w + 8 * s)
        ui.text(render::tr("(scroll for more)"), box.x + w - pad, back.y + (bh - ui.textHeight(ui.textScale)) / 2,
                theme::kDim, ui.textScale, Align::Right);
    if (ui.button(back, render::tr("Back"), ButtonStyle::Primary) || ui.takeBack()) {
        pauseBriefing_ = false;
        ui.resetFocus(2);
    }
}

// In-game options (the original's Esc menu has game speed and scroll rate sliders too). The rows
// scroll (wheel, scroll bar, keyboard focus) when the window is too small; Back stays fixed below.
void Session::drawPauseOptions(Ui& ui) {
    const float s = Ui::bodyScaleFor(outW_, outH_);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    const float w = std::min(880 * s, outW_ - 20.0f), rh = 34 * s, gap = 6 * s, bh = 40 * s;
    constexpr int kRows = kInGameOptionRows + 3;  // no Graphics row in game; + the volumes, skirmish music
    const float rowsH = kRows * (rh + gap) - gap + 8 * s;
    const float chrome = 80 * s + 16 * s + bh + 24 * s;  // title, gap, Back, bottom margin
    const float h = std::min(chrome + rowsH, outH_ - 20.0f);
    const SDL_FRect box{std::round(outW_ / 2.0f - w / 2), std::round(outH_ / 2.0f - h / 2), w, h};
    ui.panel(box);
    const float ts = ui.textScale + 1;
    ui.text(render::tr("Options"), box.x + w / 2, box.y + 18 * s, theme::kTitle, ts, Align::Centre);
    const SDL_FRect view{box.x + 14 * s, box.y + 76 * s, w - 34 * s, h - chrome + 4 * s};
    const float y = ui.beginScroll(view, pauseOptionsScroll_, rowsH, std::max(4.0f, 5 * s)) + 4 * s;
    auto row = [&](int i) { return SDL_FRect{box.x + 20 * s, y + i * (rh + gap), w - 46 * s, rh}; };
    const int n = inGameOptionRows(ui, settings_, row);
    ui.slider(row(n), render::tr("Music volume"), settings_.musicVolume);
    ui.slider(row(n + 1), render::tr("Sound volume"), settings_.soundVolume);
    {
        int shuffle = settings_.musicShuffle ? 1 : 0;
        if (ui.choice(row(n + 2), render::tr("Skirmish music"), shuffle, {render::tr("Original (one track)"), render::tr("Shuffle")}))
            settings_.musicShuffle = shuffle == 1;
    }
    ui.endScroll();
    // Enhanced / 3D: "Adjust on the battlefield" (the live adjust mode) beside Back.
    const bool adjust = settings_.enhanced();
    const float adjW = adjust ? std::min(w - 48 * s - 200 * s - 10 * s,
                                         std::max(200 * s, ui.textWidth(render::tr("Adjust on the battlefield"), ui.textScale) + 28 * s))
                              : 0.0f;
    const float pairW = adjust ? adjW + 10 * s + 200 * s : 200 * s;
    const SDL_FRect back{box.x + w / 2 - pairW / 2 + (adjust ? adjW + 10 * s : 0), box.y + h - bh - 24 * s, 200 * s, bh};
    if (adjust && ui.button(SDL_FRect{back.x - 10 * s - adjW, back.y, adjW, bh}, render::tr("Adjust on the battlefield"))) {
        openLiveAdjust();
        return;
    }
    if (ui.button(back, render::tr("Back"), ButtonStyle::Primary) || ui.takeBack()) {
        pauseOptions_ = false;
        ui.resetFocus(1);
    }
}

void Session::openLiveAdjust() {
    if (!settings_.enhanced()) return;  // the display adjustments are Enhanced / 3D only
    pauseOptions_ = true;
    liveAdjust_ = true;
    liveAdjustStart_ = LiveAdjustValues{settings_.brightness, settings_.contrast,  settings_.gamma,
                                        settings_.saturation, settings_.naturalGrade, settings_.effectsIntensity};
    pauseOpened_ = true;  // the focus starts on the first control
}

// The live adjust bar: the battlefield above it is the frame itself (paused, undimmed), so every change shows at
// once. One row when everything fits, else two (sliders | the rest), the sliders in a 2 x 2 grid on narrow screens.
void Session::drawLiveAdjust(Ui& ui) {
    if (pauseOpened_) {
        ui.resetFocus(0);
        pauseOpened_ = false;
    }
    const auto close = [&] {
        liveAdjust_ = false;
        ui.resetFocus(0);
    };
    if (!settings_.enhanced()) { close(); return; }
    const float s = Ui::bodyScaleFor(outW_, outH_);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    const Settings::PresetValues before = settings_.presetValues();
    // The display adjustments need the half-float canvas pass, which Direct3D 12 does not get (render3d::gpuHdrOk).
    const bool picture = render3d::gpuHdrOk();
    const bool grade = settings_.threeD();
    const int nSliders = picture ? 4 : 0, nChoices = 1 + (grade ? 1 : 0);
    const float rh = 34 * s, gap = 8 * s, pad = 10 * s;
    // The battlefield's part of the screen (the Enhanced sidebar stays as it is; phones: the safe area).
    const float x0 = phone_ ? safe_.x : 0.0f, x1 = phone_ ? safe_.x + safe_.w : float(std::max(viewW_, 64));
    const float bottom = phone_ ? safe_.y + safe_.h : float(outH_);
    const float avail = x1 - x0 - 2 * pad - 2 * 8 * s;
    // (Ui::slider gives the label about half the cell: a slider cell narrower than ~400 px leaves a stub track.)
    const float sliderMin = 400 * s, choiceMin = 230 * s, buttonW = 110 * s;
    const float oneRow = nSliders * sliderMin + nChoices * choiceMin + 2 * buttonW + (nSliders + nChoices + 1) * gap;
    const bool single = oneRow <= avail;
    const bool grid = !single && nSliders > 0 && nSliders * sliderMin + (nSliders - 1) * gap > avail;  // 2 x 2 sliders
    const int sliderRows = nSliders == 0 ? 0 : grid ? 2 : 1;
    const int rows = single ? 1 : sliderRows + 1;
    const float barH = rows * rh + (rows - 1) * gap + 2 * pad;
    const SDL_FRect bar{std::round(x0 + 8 * s), std::round(bottom - barH - 8 * s), std::round(x1 - x0 - 16 * s), std::round(barH)};
    ui.panel(bar);
    const float ix = bar.x + pad, iw = bar.w - 2 * pad;
    auto rowY = [&](int r) { return bar.y + pad + r * (rh + gap); };
    // Lays out n cells of the given weights across [ix, ix + iw) on row r.
    std::vector<SDL_FRect> cells;
    auto layoutRow = [&](int r, const std::vector<float>& weights) {
        float total = 0;
        for (float w : weights) total += w;
        const float room = iw - gap * float(weights.size() - 1);
        float x = ix;
        for (float w : weights) {
            const float cw = std::floor(room * w / total);
            cells.push_back(SDL_FRect{x, rowY(r), cw, rh});
            x += cw + gap;
        }
    };
    if (single) {
        std::vector<float> wts;
        for (int i = 0; i < nSliders; ++i) wts.push_back(sliderMin);
        for (int i = 0; i < nChoices; ++i) wts.push_back(choiceMin);
        wts.push_back(buttonW);
        wts.push_back(buttonW);
        layoutRow(0, wts);
    } else {
        if (sliderRows == 1) layoutRow(0, std::vector<float>(std::size_t(nSliders), 1.0f));
        else if (sliderRows == 2) { layoutRow(0, {1.0f, 1.0f}); layoutRow(1, {1.0f, 1.0f}); }
        std::vector<float> wts(std::size_t(nChoices), choiceMin);
        wts.push_back(buttonW);
        wts.push_back(buttonW);
        layoutRow(sliderRows, wts);
    }
    std::size_t c = 0;
    if (picture) {
        ui.slider(cells[c++], render::tr("Brightness"), settings_.brightness, Settings::kMinDisplayAdjust,
                  Settings::kMaxDisplayAdjust, settings_.brightness > 0 ? "+" + std::to_string(settings_.brightness) : std::to_string(settings_.brightness));
        ui.slider(cells[c++], render::tr("Contrast"), settings_.contrast, Settings::kMinDisplayAdjust,
                  Settings::kMaxDisplayAdjust, settings_.contrast > 0 ? "+" + std::to_string(settings_.contrast) : std::to_string(settings_.contrast));
        char g[16];
        std::snprintf(g, sizeof g, "%.2f", double(settings_.gamma) / 100.0);
        ui.slider(cells[c++], render::tr("Gamma"), settings_.gamma, Settings::kMinGamma, Settings::kMaxGamma, g);
        ui.slider(cells[c++], render::tr("Saturation"), settings_.saturation, Settings::kMinDisplayAdjust,
                  Settings::kMaxDisplayAdjust, settings_.saturation > 0 ? "+" + std::to_string(settings_.saturation) : std::to_string(settings_.saturation));
    }
    if (grade) {  // docs/3d-mode.md "Realistic grade" (Reimagined)
        int g = settings_.naturalGrade ? 1 : 0;
        if (ui.choice(cells[c++], render::tr("Colour grade"), g, {render::tr("Vivid"), render::tr("Realistic")})) settings_.naturalGrade = g == 1;
    }
    {
        int v = static_cast<int>(settings_.effectsIntensity);
        if (ui.choice(cells[c++], render::tr("Effects intensity"), v,
                      {render::tr("Clean"), render::tr("Balanced"), render::tr("Cinematic")}))
            settings_.effectsIntensity = static_cast<Settings::EffectsIntensity>(v);
    }
    const LiveAdjustValues& a = liveAdjustStart_;
    const bool changed = settings_.brightness != a.brightness || settings_.contrast != a.contrast || settings_.gamma != a.gamma ||
                         settings_.saturation != a.saturation || settings_.naturalGrade != a.naturalGrade ||
                         settings_.effectsIntensity != a.effectsIntensity;
    if (ui.button(cells[c++], render::tr("Reset"), ButtonStyle::Normal, changed)) {
        settings_.brightness = a.brightness, settings_.contrast = a.contrast, settings_.gamma = a.gamma;
        settings_.saturation = a.saturation, settings_.naturalGrade = a.naturalGrade, settings_.effectsIntensity = a.effectsIntensity;
    }
    settings_.noteGraphicsEdit(before);
    if (ui.button(cells[c++], render::tr("Done"), ButtonStyle::Primary) || ui.takeBack()) close();
}

}  // namespace d2k::platform
