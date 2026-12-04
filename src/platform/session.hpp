#pragma once
// One running game: the World plus camera, input (selection, orders, sidebar, minimap),
// rendering of the map/panel/overlays, positional sound, the pause menu and the game-end
// banner. Owned by the App while a mission/skirmish is being played.

#include "game/replay.hpp"
#include "game/campaign.hpp"
#include "game/world.hpp"
#include "game/savegame.hpp"
#include "game/sound_system.hpp"
#include "platform/game_data.hpp"
#include "platform/resolution3d.hpp"
#include "platform/saves.hpp"
#include "platform/keybindings.hpp"
#include "render/radar_alarm.hpp"
#include "render/alert_log.hpp"
#include "platform/settings.hpp"
#include "render/control_groups.hpp"
#include "render/cursor.hpp"
#include "render/lighting.hpp"
#include "render/map_renderer.hpp"
#include "render/camera_smooth.hpp"
#include "render/pan_slide.hpp"
#include "render/scroll_input.hpp"
#include "render/motion.hpp"
#include "render/order_feedback.hpp"
#include "render/vehicle_motion.hpp"
#include "render/weld_fx.hpp"
#include "render/wildlife.hpp"

#include <SDL3/SDL.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <unordered_map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace d2k::render {
class ArtPack;
class TileAtlas;
class SpriteCache;
class Minimap;
class TextRenderer;
class Sidebar;
class UiSkin;
class CommandPanel;
class ClassicSidebar;
class PhoneHud;
class SceneLights;
class Effects;
class Bloom;
class Hdr;
struct ClassicAction;
}  // namespace d2k::render

namespace d2k::render3d {
class Renderer3D;
class ModelRenderer;
class TerrainBaker;
}

namespace d2k::platform {

class Audio;
class SoundBank;
class ChannelOutput;
class InGamePages;
class CheatMenu;
class Ui;
class Movies;
}
namespace d2k::net {
class NetSession;
}
namespace d2k::platform {

// Debug/demo switches from the command line.
struct NetGame;  // platform/net_game.hpp: a networked game (socket + lockstep)

struct SessionConfig {
    std::optional<std::pair<int, int>> at;  // tile to centre the view on
    float zoom = 1.0f;
    int ticks = 0;          // pre-simulated ticks
    bool battle = false;    // every armed unit attacks (demo)
    bool vfxDemo = false;   // --vfx-demo: weapons fire and explode in a gallery around --at (effects demo)
    bool selectAll = false; // select all own units
    bool asyncModels = false;  // Graphics previews: 3D models load on a worker thread (Session::setAsyncModels)
    bool reveal = false;    // no shroud (debug / screenshots)
    int killX = -1, killY = -1;  // --kill-building: destroyed before the --ticks run (debug)
    int cursorMode = 0;     // initial click mode (debug: cursor screenshots of repair/sell/target)
    // Screenshot runs (--cursor-at): the mouse rests here (window output pixels), so hover
    // tooltips show in a one-frame capture (the original's 18-frame delay counts as passed).
    std::optional<std::pair<float, float>> mouseAt;
    std::string sidebarPage;  // "starport" / "upgrade": open that sidebar page (both UIs)
    std::optional<float> cameraTilt, cameraYaw;  // 3D mode: initial camera, degrees
    bool classicPeek = false;  // --classic-peek: the classic view (original 1998 graphics) held on
    bool tacticalPause = false;  // --tactical-pause: start tactically paused (Settings::tacticalPause forced on)
    // --safe-insets L,T,R,B (points): the phone layout's safe area for screenshots on the Mac.
    std::optional<std::array<float, 4>> safeInsets;
    // Options -> Graphics previews (platform/preset_previews.hpp): the curated scene is laid out
    // in createWorld (presetPreviewScene) and the frame is drawn for this output size (offscreen
    // target, 1 pixel per point) instead of the window's.
    bool presetPreview = false;
    // A real (windowed) game: "3D resolution: Auto" may follow the frame times; one-frame runs and
    // previews keep its cap (reproducible pictures).
    bool liveTiming = false;
    int outputW = 0, outputH = 0;
    int mpView = -1;  // multiplayer: the human side this session shows (-1: the first local one)
    // A networked game (docs/multiplayer.md Phase B): the World ticks only through its lockstep;
    // the session shows the local player's side. Null: single player / hot-seat.
    std::shared_ptr<NetGame> net;
    // A replay to watch (docs/multiplayer.md "Replays"): the World is built from its start and fed its orders;
    // the session's own orders are dropped. Null: a game.
    std::shared_ptr<game::Replay> replay;
};

// LoadGame: the pause menu picked a save slot (loadSlot()); the App replaces the session.
enum class SessionResult { None, QuitToMenu, QuitApp, LoadGame };

class Session {
public:
    // Play Music event (community extended events): track to switch to, consumed by the app.
    std::string takeMusicRequest() { std::string m; m.swap(musicRequest_); return m; }
    // `audio`/`sounds` may be null (muted or headless).
    Session(SDL_Renderer* r, std::unique_ptr<GameData> data, Settings& settings, Audio* audio, SoundBank* sounds,
            const SessionConfig& cfg);
    ~Session();
    // The cutscene player (co-op, Cutscenes: Together: the end-of-mission movie). Null: no movies.
    void setMovies(Movies* m) { movies_ = m; }
    // The end movie plays or is waited for: the app keeps running the session (the lockstep must go on) under the movie.
    bool endMovieActive() const { return endMovie_ == EndMovie::Playing; }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void handleEvent(const SDL_Event& e);
    // Scrolling and fixed-step simulation for the time since the last call.
    void update();
    // Recording (--record): every update advances exactly `dt` s and the render clock follows
    // it (0 = real time).
    void setFixedStep(double dt) { fixedStep_ = dt; }
    // Draws the frame; with the pause menu / end banner drawn and handled through `ui`.
    void render(Ui& ui);

    SessionResult result() const { return result_; }
    game::GameEnd endState() const;
    // The statistics the score page needs (CSide counters of every side, the player's side).
    game::ScoreInput scoreInput() const;
    const GameStart& start() const { return data_->start; }
    const GameData& data() const { return *data_; }
    bool paused() const { return paused_; }
    // A one-time message for the player (e.g. Graphics: 3D fell back to Enhanced after a GPU failure); empty when
    // none. The App shows it over the game.
    std::string takeNotice() { return std::exchange(notice_, std::string()); }
    void setPaused(bool p);
    // Tactical pause (not original; Settings::tacticalPause, docs/STATUS.md "Tactical pause"): the
    // simulation stops (no World::tick, the interpolation phase and the effect clocks hold) while all
    // the normal input works - the orders go into the world's order queue and run on the first tick
    // after the resume, exactly as if given at that tick. Separate from the Esc pause menu (paused_):
    // the menu opens over it and closing the menu returns to it. Space / the Pause key / the touch
    // Pause button toggle it; it ends by itself when the setting is turned off or the game ends.
    bool tacticallyPaused() const { return tacticalPaused_; }
    bool tacticalPauseAvailable() const;
    float upgradePulse() const;
    void toggleTacticalPause();
    void showPauseOptions() { pauseOptions_ = true; }  // pause menu on its options page
    // Pause menu on its save (true) / load (false) slot page.
    void showPauseSlots(bool saving) { setPaused(true); openSlots(saving); }
    // Screenshot runs: open a pause page by its --menu-page name (Original graphics: the
    // original in-game pages "pause", "pause-save", "pause-load", "pause-delete", "pause-abort",
    // "pause-restart", "pause-briefing", "pause-options"; Enhanced: the modern pause menu).
    void showPausePage(const std::string& name);
    void restart();

    // Save games (platform/saves.hpp). saveToSlot writes the current state (between ticks);
    // applySave replaces the freshly created world of a session started with gameStartOf(meta)
    // by the saved state and restores the camera (throws game::SaveError).
    bool saveToSlot(int slot, std::string& error, const std::string& name = {});
    void applySave(const game::SaveMeta& meta, std::span<const std::uint8_t> worldSection);
    int loadSlot() const { return loadSlot_; }
    // PlayMentatSound 0x46f900 from the UI (e.g. "GAMESAVED"): H_/O_/S_ + name by the
    // player's house through the speech queue (E_ for the Emperor: OpenD2K's own announcer).
    void mentatSpeech(const char* name, bool queue);
    const char* mentatPrefix() const;  // S_ / H_ / O_ / E_ by the player's house, nullptr = silent
    // FUN_004762f0: a UI sample by name on any channel (in-game menus: "BUTTON").
    void uiSound(const char* name);
    void runTicks(int n);  // simulate n model ticks now (command line: --load N --ticks M)
    // Graphics previews: centre the view on world pixel (x, y) at `zoom` (Enhanced / 3D; Original
    // keeps 1:1) with the 3D camera tilt / yaw in degrees; one model tick without input or sound.
    void previewCamera(float x, float y, float zoom, float tiltDeg, float yawDeg);
    void previewTick();
    // Graphics previews: the 3D models load on a worker thread (the menu keeps running, the scene shows
    // billboards meanwhile); modelsLoading() is true until they are in. Games load them synchronously.
    void setAsyncModels(bool on) { asyncModels_ = on; }
    bool modelsLoading() const { return modelsJob_.valid(); }
    SDL_Rect battlefieldRect() const;  // output pixels of the drawn battlefield

    // Mouse cursor for the mouse at (x, y) output pixels this frame (render/cursor.hpp), with
    // the scale it is drawn at: the original UI scale (Original) or a matching smooth scale
    // with the upscaled frames (Enhanced).
    struct CursorChoice {
        render::Cursor id = render::Cursor::Arrow;
        float scale = 1;
        bool hq = false;
    };
    CursorChoice cursorAt(float x, float y);

    // Touch input (platform/touch_controls.hpp). Points are window coordinates, like mouse
    // events; the gestures arrive as synthetic mouse events through handleEvent plus these.
    // Hud: the phone layout's top bar / tabs (tap = press, long press on a quick-build icon = its
    // menu, a horizontal swipe on the drawer tab or the drawer opens / closes the drawer).
    enum class TouchZone { Battlefield, Radar, Panel, Hud };
    TouchZone touchZone(float x, float y) const;
    // The battlefield's rectangle in window coordinates (the touch buttons sit inside it).
    SDL_FRect touchBattlefield() const;
    bool touchPlacing() const;            // a building / cheat spawn follows the pointer
    bool touchZoomable() const { return !classicUi(); }  // Original graphics: fixed scale
    // While on, clicks follow the Original mouse scheme whatever Settings::controls says
    // (the touch scheme is built on it: tap = select / move / attack).
    void setTouchInput(bool on) { touchInput_ = on; }
    void touchPan(float dx, float dy);    // the finger moved by (dx, dy): the map follows it
    void touchPanEnd(bool fling);         // the pan's finger lifted (Smooth camera: fling momentum)
    void touchZoom(float factor, float x, float y);  // pinch, around (x, y)
    void touchRotate(float radians);      // 3D: two-finger twist turns the camera
    // A tap that would do nothing (no own unit selected, nothing under it, no click mode):
    // deselects (also another side's object being viewed) and returns true.
    bool touchTapNothing(float x, float y);
    // Double-click or double tap on an own unit: every own unit of that type on screen; false if no own unit.
    bool selectVisibleUnitsOfTypeAt(float x, float y);
    enum class TouchCommand { Stop, Deploy, Guard, Menu, Deselect, TacticalPause };
    void touchCommand(TouchCommand c);
    void touchGroup(int grp, bool assign) { controlGroup(grp, assign); }
    bool touchGroupUsed(int grp) const;   // any own unit in control group grp
    bool infantrySprites3d() const;      // Settings::infantry3d = Sprites with the art pack's models (3D)
    float infantryScaleDrawn() const;    // Settings::infantryScale as drawn (1 in Graphics: Original / the classic view)
    // 2D (Enhanced): a world point on an infantry unit drawn bigger (Settings::infantryScale) moves onto that unit's
    // position, so picking follows the drawn size; the units must be at their drawn positions.
    void snapToDrawnInfantry(float& wx, float& wy) const;
    int groupNumbersMode() const;        // Settings::groupNumbers as drawn (0 off in Graphics: Original)

    // Phone layout (Settings::touchLayout; render/phone_hud.hpp, docs/ios.md "Phone layout"):
    // decided per frame in layout() (Enhanced / 3D only).
    bool phoneLayout() const { return phone_; }
    bool phoneHidden() const { return phone_ && phoneHidden_; }  // Hide UI: only the show tab
    SDL_FRect phoneSafeArea() const { return safe_; }  // output pixels
    float phoneIconPx() const;                          // the UI size's icon size in output pixels
    float phoneAlpha() const;                           // HUD opacity (fades when idle)
    render::UiSkin* phoneSkin() const;
    void touchActivity();                               // a finger went down: the HUD wakes up
    int touchQuickType(float x, float y) const;         // a quick-build icon's unit type there, -1
    bool touchQuickPinned(int type) const;
    void touchTogglePin(int type);
    // A horizontal swipe from (x0, y0) by dx: on the drawer tab / right edge (left: open) or the
    // open drawer (right: close). True when it acted.
    bool touchSwipe(float x0, float y0, float dx, float dy);

    // Classic view (Settings::classicView, docs/enhanced-graphics.md "Classic view"): Enhanced /
    // 3D only - the battlefield drawn in the original 1998 graphics (original tiles, pixel-exact
    // sprites, Classic effects and shroud, the original selection overlay) while the key is held
    // (Hold) or until it is pressed again (Toggle). Render only: the world, camera, selection and
    // orders are untouched. press(true/false) = the Tab key / the touch "1998" button down / up.
    bool classicPeekAvailable() const {
        return appliedGraphics_ != Settings::Graphics::Original && settings_.classicView != Settings::ClassicView::Off;
    }
    void classicPeekPress(bool down);
    bool classicPeek() const;

private:
    bool originalControls() const { return touchInput_ || settings_.controls == Settings::Controls::Original; }
    // Window point -> the battlefield coordinates handleEvent uses (Original: game pixels
    // below the options bar); false when (x, y) is not on the battlefield.
    bool toBattlefield(float& x, float& y) const;
    void zoomAround(float factor, float mx, float my);  // wheel / pinch zoom around a view point
    bool touchInput_ = false;
    // Phone layout state (render/phone_hud.hpp).
    bool phoneWanted(int ptW, int ptH) const;
    void layoutPhone(int ptW, int ptH);
    void renderPhoneUi(game::World& world);
    bool phoneMouseDown(float x, float y, int button);  // true when the HUD took the press
    void phoneSidebarAction(int kind);                   // auto-close the drawer while placing / targeting
    bool sidebarLive(float x, float y) const;            // the sidebar is drawn (phone: drawer open) and under (x, y)
    void saveQuickBuild();
    std::unique_ptr<render::PhoneHud> hud_;
    bool phone_ = false, phoneHidden_ = false, phoneDrawer_ = false, phoneReopen_ = false;
    int phoneRadar_ = 0;  // 0 small, 1 large, 2 off
    SDL_FRect safe_{};
    Uint64 hudActiveNs_ = 0;
    bool hudIdleForced_ = false, hudAwakeForced_ = false;  // screenshots: --sidebar-page idle / awake
    bool quickResort_ = false;    // re-sort the quick-build strip now (a pin changed)
    std::vector<int> quickPins_;
    std::unordered_map<int, int> quickCounts_;
    void createWorld();
    // Graphics mode (Settings::graphics): Original = 1x sprites/tiles, original selection
    // overlays and the original sidebar (ClassicSidebar); Enhanced = HQ sprites + modern panel.
    void syncGraphics();
    void logModelCoverage() const;  // Graphics: 3D: types without a model (syncModels)
    void syncVisuals();  // Enhanced art pack + effects (Settings::artPack / effects)
    void syncTerrain();  // the tile atlas + the Enhanced designed terrain (Settings::terrain2d)
    // 3D mode (docs/3d-mode.md): creates / drops the 3D renderer for Settings::graphics ThreeD;
    // without SDL_gpu the session stays Enhanced (logged once).
    void sync3d();
    void syncModels();
    // The 3D renderer while it draws the battlefield (nullptr in 2D and during the classic view,
    // which shows the 2D original view; input then maps through the 2D camera too).
    render3d::Renderer3D* view3d() const { return classicPeek() ? nullptr : r3d_.get(); }
    bool use3d() const { return view3d() != nullptr; }
    // Battlefield view pixel -> world pixel: the 2D camera, or a 3D pick (units: snap to a unit
    // drawn under the point; else the terrain point).
    void screenToWorld(float sx, float sy, float& wx, float& wy, bool units = true) const;
    // World beyond the map (3D Reimagined; docs/3d-mode.md): shown? (the camera margin); the red cross.
    static constexpr float kSurroundScroll = 5 * 32.0f;  // world px the 3D view may go past a map edge
    bool surroundWanted() const;
    bool cameraBeyond() const;
    bool beyondMap(float sx, float sy) const;
    bool shroudFadeWanted() const;  // Shroud = Soft (Enhanced / 3D): the reveal dissolve (render/soft_shroud.hpp)
    bool naturalGradeWanted() const;  // Realistic grade (3D Reimagined; docs/3d-mode.md): shown?
    void markOutside(float sx, float sy, bool click);
    // Scrolls the view by (dx, dy) world pixels along the screen axes (3D: turned by the yaw).
    void panView(float dx, float dy, bool keepSpeed = false);  // keepSpeed: keys / edges / trackpad scroll slide along a 3D map edge at full speed
    bool mapScreenBox3d(float& minx, float& maxx, float& miny, float& maxy) const;
    void camera3dCentreRange(render::PanRange& rx, render::PanRange& ry) const;
    // Trackpad scrolling (issue #9; render/scroll_input.hpp). trackpadWheel: is this wheel event a trackpad's
    // (per Settings::scrollDevice; Auto classifies and logs changes at debug level). Two-finger scroll then pans
    // (panByScroll, view pixels of the event's x / y) and, with the right button held, zooms (a right button + scroll
    // is a gesture: no deselect / order on release). Pinch zooms around the cursor.
    bool trackpadWheel(const SDL_MouseWheelEvent& w);
    void panByScroll(const SDL_MouseWheelEvent& w);
    void pinchZoom(float scale);
    render::ScrollClassifier scrollClass_;
    void refreshBoxAnchor();
    // 3D: unit (pixel position) is inside the view-pixel box.
    bool unitInScreenBox(const game::Unit& u, float x0, float y0, float x1, float y1) const;
    bool classicUi() const { return appliedGraphics_ == Settings::Graphics::Original && classic_ != nullptr; }
    bool handleClassicEvent(SDL_Event& e);  // Original UI input; translates map events to map coords
    void classicAction(const render::ClassicAction& a);
    // A unit icon click from either sidebar: the original pick / cancel orders, or with
    // Settings::productionQueue Extended the counted queue (re/notes/economy.md §10).
    void unitIconClick(int type, bool cancel);
    void classicMapClick(float mx, float my);  // repair / sell / weapon-target cursor modes
    void drawWeaponRanges(const game::World& world, const render::Camera& cam);
    void drawSuperweaponReticle(const render::Camera& cam);
    void drawOffscreenThreat(const render::Camera& cam);
    void drawStatusOverlays(const game::World& world, const render::Camera& cam);
    void drawKillPopups(const game::World& world, const render::Camera& cam);  // "+1" over the player's killers
    void drawWormWarnings(const game::World& world, const render::Camera& cam);  // sand tremor under a hunted unit
    void drawVeteranChevrons(const game::World& world, const render::Camera& cam);  // rank marks (game/veterancy.cpp)
    void drawPromotions(const game::World& world, const render::Camera& cam);  // the rank-up flash
    void drawIdleHarvesterBadge(const game::World& world);
    void drawSpecialStatusPill(const game::World& world);
    void drawIdleArmyBadge(const game::World& world);
    void drawAlertLog();                 // alert history rows at the battlefield's right edge
    int alertRowAt(float x, float y) const;  // the row under a point, or -1
    void drawPlacement(const game::World& world);
    void unitResponse(bool order);
    void unitVoice(int type, bool order);  // one unit type's select / order voice (speech queue)
    // Sounds (re/notes/audio.md): the original's channel rules through game::SoundSystem.
    int sfxVolume() const;                 // SFXVolume 0..100 from the settings
    int sampleOf(const game::SoundEvent& ev) const;
    void playSoundEvents(const game::World& world);
    void queueSpeech(int sample, bool queue, int throttle = 0, int priority = 0);
    game::SoundView soundView() const;
    void playDropInSounds(const game::World& world, const render::Effects& fx);  // drop-in landings (3D)
    void selectInRect(float x0, float y0, float x1, float y1, bool additive);
    // Original mouse scheme (HandleBattlefieldClick 0x4433a0, left button released).
    void originalLeftClick(float sx, float sy);
    bool originalBoxSelect(float x0, float y0, float x1, float y1, bool additive, bool drag = false);  // SelectAllUnitsInArea 0x4a5ae0
    bool boxSkipsHarvester(const game::Unit& u) const;  // Modern controls: a drag box leaves harvesters out
    void deselectAll();
    bool anyUnitSelected() const;
    // The battlefield hotkeys (keybindings.hpp, the one key table): the key's action; false = not handled here.
    KeyContext keyContext() const;
    bool doHotkey(KeyAction a);
    void centreOnSelection();  // Home: the selected units (else buildings), CenterViewportOnSelectedUnits 0x4a5c00
    void centreOnBase();       // H: the primary construction yard, CSide_46CF10_HKEY_BattleFieldPos 0x46cf10
    void selectNextUnit();     // N: SelectNextUnit 0x4a5de0, then centre on it
    void selectNextFactory(int dir);  // B / Shift+B (not original): the next / previous production building

    std::pair<int, int> placementTile(float sx, float sy) const;
    bool centreFromMinimap(float sx, float sy);
    bool minimapPoint(float sx, float sy, float& wx, float& wy) const;  // minimapLive + inside the minimap
    // The radar works (World::radarActive): the radar shows objects and takes orders.
    bool radarOn() const;
    // The radar box moves the camera: a working radar, or Settings::minimapNav ("Minimap without
    // radar: Navigate", not original) - then the terrain alone is shown and orders stay radar-only.
    bool minimapLive() const;
    // Minimap without radar resolved for the current graphics mode (Settings::minimapNavigates).
    bool minimapNavigate() const;
    // Graphics: 3D: the ground footprint of the visible battlefield (0..viewW_ x 0..viewH_ seen by
    // the eased 3D camera, on the plane through the look-at point), world pixels, clipped to the
    // map - the minimap's view frame. False when not in 3D (the 2D rectangle applies).
    bool viewFootprint3D(std::vector<SDL_FPoint>& poly) const;
    // Places the 3D view so the ground point under the visible battlefield's centre is (wx, wy),
    // keeping zoom / yaw / tilt (2D: cam_ centred on it, as before).
    void centreViewOn(float wx, float wy);
    // Enhanced: (x, y) is over a UI panel (right-hand panel, top plates, selection panel).
    bool overUi(float x, float y) const;
    // Control group 1..10: select its units, or (assign) make the selection the group.
    void controlGroup(int grp, bool assign);
    void drawControlGroups();
    int controlGroupAt(float x, float y) const;
    std::array<SDL_FRect, 10> groupCards_{};
    void syncUiArt();
    void layout();
    void drawPauseMenu(Ui& ui);
    void drawPauseOptions(Ui& ui);
    // Live adjust mode ("Adjust on the battlefield", 0.0.4; not original): the in-game options hide, the paused
    // battlefield shows undimmed with a compact bar at the bottom (display adjustments, 3D colour grade, effects
    // intensity, Reset to the values on opening, Done / Esc back to the options page). Enhanced / 3D only.
    void openLiveAdjust();
    void drawLiveAdjust(Ui& ui);
    void drawPauseBriefing(Ui& ui);  // the mission briefing (the original's RECAP page)
    void openBriefing();
    void buildBriefing();
    bool hasBriefing();              // campaign / custom mission with briefing text
    std::string recapFile() const;   // IG<h><n>MIS, "" = none (skirmish)
    void openSlots(bool saving);
    void drawPauseSlots(Ui& ui);
    void drawEndPrompt(Ui& ui);
    // Original graphics: the original in-game pages (InGamePages) instead of the modern menu.
    void drawOriginalMenu(Ui& ui);
    void ensurePages(Ui& ui);

    SDL_Renderer* r_;
    std::unique_ptr<GameData> data_;
    Settings& settings_;
    Audio* audio_;
    SoundBank* sounds_;
    SessionConfig cfg_;
    game::SoundSystem snd_;
    void requestSpeech(int sample, bool queue, int throttle, int priority, std::uint32_t ticks);
    std::unique_ptr<ChannelOutput> out_;

    std::unique_ptr<render::ArtPack> artPack_;  // before the caches that point at it
    std::vector<std::uint8_t> redesignedTypes_;  // per building type: redesigned art (prepareLighting)
    std::vector<std::uint8_t> redesignedUnitTypes_;  // per unit type: the same
    std::string appliedArtPack_;
    // The rendered pack's fx_weld anchors (2D Enhanced: weld flashes in the redesigned works).
    render::PackAnchors packAnchors_;
    // Particle density of the Modern effects' continuous emitters by the Quality preset (Low: phones).
    float effectDetail() const {
        return settings_.msaa <= 1 && !settings_.hdr ? 0.45f : settings_.msaa == 2 ? 0.7f : 1.0f;
    }
    const render::EffectAnchors* packAnchors2D() const {
        return appliedGraphics_ == Settings::Graphics::Enhanced && !packAnchors_.empty() ? &packAnchors_ : nullptr;
    }
    // Enhanced production icons (syncUiArt): the chosen art pack, or the first installed one.
    std::unique_ptr<render::ArtPack> uiArtPack_;
    std::string appliedUiPack_ = "-";
    std::unique_ptr<render::TileAtlas> atlas_;
    std::unique_ptr<render::SpriteCache> sprites_;
    std::unique_ptr<render::MapRenderer> mapRenderer_;
    std::unique_ptr<render::Minimap> minimap_;
    std::unique_ptr<render::TextRenderer> text_;
    // Enhanced in-game UI (docs/enhanced-graphics.md "In-game UI"): materials, radar block and
    // top plates, production panel (icons from iconSprites_: HQ + the UI art pack).
    std::unique_ptr<render::UiSkin> skin_;
    std::unique_ptr<render::CommandPanel> command_;
    std::unique_ptr<render::SpriteCache> iconSprites_;
    std::unique_ptr<render::Sidebar> sidebar_;
    std::unique_ptr<render::SpriteCache> uiSprites_;
    std::unique_ptr<render::ClassicSidebar> classic_;
    Settings::Graphics appliedGraphics_ = Settings::Graphics::Original;
    // Original UI click mode (DAT_00516438): 0 none, 2 repair, 3 sell, 4/5 pick a target for
    // the ornithopter / death hand (weaponBehaviour_).
    int cursorMode_ = 0, weaponBehaviour_ = -1;
    int mapTop_ = 0;  // battlefield top in output pixels (the original options bar)
    float rawMouseX_ = 0, rawMouseY_ = 0;
    std::unique_ptr<game::World> world_;
    // Cursor: last choice (kept while the left button is held) and this frame's view scroll
    // (direction -1/0/1 and whether the view is clamped at that edge) for the scroll arrows.
    render::Cursor lastCursor_ = render::Cursor::Arrow;
    int scrollDx_ = 0, scrollDy_ = 0;
    bool scrollBlockedX_ = false, scrollBlockedY_ = false;

    render::Camera cam_;
    // 3D mode: renderer + the wanted yaw / tilt (radians); the view centre and zoom come from cam_.
    std::unique_ptr<render3d::ModelRenderer> models3d_;  // before r3d_ (which points at it)
    std::string appliedModels_;
    // The art-pack folders behind the 3D choices (file system scans: looked up when the choice changes, not
    // every frame - a pack installed during a game is picked up by the next game).
    std::string modelPackKey_, modelPackPath_, modelOverlayPath_;
    std::string threeDPackFor_, threeDPackName_;
    bool threeDPackKnown_ = false;
    std::unique_ptr<render3d::Renderer3D> r3d_;
    // setAsyncModels: the models being read (declared after models3d_ / r3d_: joined first on destruction).
    bool asyncModels_ = false;
    double lastCycleSeconds_ = 0;  // the day / night cycle clock at the last frame (Settings::cyclePhase)
    // (a shared_ptr: its deleter is made in session.cpp, where ModelRenderer is complete)
    std::future<std::shared_ptr<std::unique_ptr<render3d::ModelRenderer>>> modelsJob_;
    std::string modelsJobKey_;
    bool modelsAfterWorld_ = false;  // syncModels ran before the world existed: again after createWorld
    bool threeDFailed_ = false, snapCamera_ = true, middleDrag_ = false;
    // GPU failures (render3d/gpu.hpp, issue #3): render3d::gpuFailures() when the 3D renderer was made; more since
    // then (a failed submission) or the models' pipelines failing drop Graphics: 3D for this game (Enhanced) with a
    // one-time message (takeNotice).
    int gpuFailuresAt3d_ = 0;
    std::string notice_;
    // Enhanced "Terrain: Designed" (render3d/terrain_bake.*): the baked terrain chunks.
    std::unique_ptr<render3d::TerrainBaker> baker_;
    bool bakerFailed_ = false;
    // Time of day / Modern lighting (render/lighting.hpp; Enhanced / 3D only): this frame's light,
    // the lamps on units and buildings, bloom. prepareLighting sets them up for the frame (view =
    // the ground rectangle shown, world px); false = the old light (nothing to do).
    render::SceneLight light_;
    std::unique_ptr<render::SceneLights> sceneLights_;
    std::unique_ptr<render::Bloom> bloom_;
    std::unique_ptr<render::Hdr> hdr_;  // the HDR tone map (Settings::hdr; render/hdr.*)
    render::Hdr* hdrIfOn();             // hdr_ when HDR rendering is on and available, else nullptr
    bool prepareLighting(const game::World& w, bool threeD, const float view[4]);
    std::string appliedTerrainKey_;
    float camYaw_ = 0, camTilt_ = 0.7f;
    // Classic view: the original-graphics battlefield, built on first use and kept while the
    // session lives (instant afterwards): the original tile atlas, a 1x sprite cache (no art pack)
    // and a MapRenderer set up like Graphics: Original; drawn at 1 world pixel per texel into
    // peekTarget_, then scaled to the Enhanced zoom (nearest / pixel-art filtering).
    void ensureClassicPeek();
    void drawClassicPeek(const game::World& world, const game::Scenario& s, int viewW, int viewH);
    void drawClassicPeekLabel();
    std::unique_ptr<render::TileAtlas> peekAtlas_;
    std::unique_ptr<render::SpriteCache> peekSprites_;
    // Graphics: 3D with the PS1 models: the original sprites (no art pack, the built-in Scale2x like Enhanced's
    // "upscaled" art) for the types the disc has no model for (docs/3d-models.md); made on first use.
    std::unique_ptr<render::SpriteCache> originalSprites_;
    std::unique_ptr<render::MapRenderer> peekMap_;
    SDL_Texture* peekTarget_ = nullptr;
    bool peekHeld_ = false, peekToggled_ = false, peekWasOn_ = false;
    Uint64 lastRenderNs_ = 0;
    // 3D resolution (Settings::resolution3d; platform/resolution3d.hpp): the Auto scale, and this
    // frame's CPU work for it (update() start .. the 3D view drawn).
    Resolution3D res3d_;
    Uint64 updateStartNs_ = 0, frameCpuNs_ = 0;
    // Order feedback (render only): the original's cursor puffs (Graphics: Original) / modern
    // markers (Enhanced, 3D); flickerClock_ counts the attack-order flicker down at the original's
    // 60 drawn frames per second whatever the display rate.
    render::OrderFeedback orderFeedback_;
    double flickerClock_ = 0;
    enum class Feedback { Move, AttackGround, AttackUnit, AttackBuilding, RadarMove, AttackMove, RadarAttackMove, Patrol, RadarPatrol };
    void orderFeedback(Feedback kind, float wx, float wy, int targetSide = -1, int targetIndex = -1);
    // Minimap / radar order (Original controls: left click with units selected, like the original
    // radar; Modern controls: right click; Ctrl: force attack). Returns true when an order went out.
    bool minimapOrder(float wx, float wy, bool smart);
    // Attack-move (not original; Settings::attackMove, game/attack_move.cpp): A held (both control
    // schemes) or pressed once before the click (Modern controls, like StarCraft; Esc / a right
    // click / the order click ends it). attackMoveClick: the order for a battlefield click at world
    // (wx, wy) - an enemy under the cursor is attacked as usual, anything else is an attack-move to
    // the cell. attackMoveHeld: the A key is down now (the keyboard state, so focus loss clears it).
    bool attackMoveArmed_ = false;
    bool patrolArmed_ = false;  // with attackMoveArmed_: the armed click is a patrol (W), not an attack-move
    bool patrolPending() const { return attackMoveArmed_ && patrolArmed_; }
    bool planPlacing_ = false;  // with placingType_: the click plans the building in production (build plans)
    // Wall lines (build plans): a ready wall's placement click starts a drag; the release lays the line.
    bool wallDrag_ = false;
    int wallDragX_ = 0, wallDragY_ = 0;
    bool wallLineAllowed() const;
    std::vector<std::pair<int, int>> wallLine(int x1, int y1) const;  // from the drag start, straight
    void finishWallLine(int x1, int y1);
    bool attackMoveHeld() const;
    bool attackMoveActive() const;
    bool attackMoveClick(float wx, float wy);
    int playerSide_ = 0;  // the local viewer's side (multiplayer: one of the human sides)
    // Lobby rules (docs/multiplayer.md): a multiplayer game takes every option that changes the
    // simulation from its start (GameStart::mp / World::mpRules), never from this machine's
    // settings; single player reads the settings as before.
    bool mpGame() const { return world_ && world_->multiplayer(); }
    // The lobby rule "Sync day/night" of this network game / replay (game::kDayNightOff = each player's own setting).
    int syncedDayNight() const;
    // Networked game (Phase B): ticks via NetSession, local side only, chat, waiting / desync banner.
    bool netGame() const { return net_ != nullptr; }
public:
    std::uint32_t gameTicks() const { return world_ ? world_->gameTicks() : 0; }
    bool isNetGame() const { return net_ != nullptr; }
    bool isReplay() const { return replay_ != nullptr; }
private:
    void stepSimulation(double dt);
    void netEvents();
    void updateEndMovie(net::NetSession& ns);  // Cutscenes: Together: the victory / defeat movie, then every human's "done" (session_net.cpp)
    void drawEndWaiting(Ui& ui);
    enum class EndMovie : std::uint8_t { None, Playing, Waiting, Done } endMovie_ = EndMovie::None;
    bool endMovieSent_ = false;
    Uint64 endMovieSince_ = 0;
    Movies* movies_ = nullptr;
    void drawNetOverlay(Ui& ui);
    bool handleChatEvent(const SDL_Event& e);
    // Phase C (session_net.cpp): stamped pause / resume (Space / Pause key, the menu), surrender, the
    // host's "drop player" button, co-op partner markers on the units a partner ordered, map pings
    // (Alt+click), and the network page of the Esc menu.
    void netRecordOrders();
    void drawNetMarkers(Ui& ui, const std::function<bool(float, float, float&, float&)>& toScreen, float zoom);
    bool handleNetClick(const SDL_Event& e);
    void netTogglePause();
    bool netPausedHard() const;  // paused without the tactical-pause rule: no orders
    void drawNetPauseMenu(Ui& ui);
    struct NetMarker {
        int side = 0, unit = -1, player = 0;
        Uint64 until = 0;
    };
    std::vector<NetMarker> netMarkers_;
    struct NetPing {
        float x = 0, y = 0;  // map pixels
        int player = 0;
        Uint64 since = 0;
    };
    std::vector<NetPing> netPings_;
    struct NetButton {
        SDL_FRect r{};
        int action = 0;  // 1 drop player, 2 resume, 3 pause
        int player = -1;
    };
    std::vector<NetButton> netButtons_;
    Uint64 surrenderArmed_ = 0;  // the menu's Surrender asks again within 3 s
    void renderFrame(Ui& ui);
    // D2K_INPUT_CHECK=1 (debug, input_check.cpp): scripted end-to-end check of the enter orders (repair pad / refinery)
    // through handleEvent and the 3D picking, per camera pose and controls scheme; the result is logged.
    void inputCheck();
    std::shared_ptr<NetGame> net_;
    struct NetNotice {
        std::string text;
        Uint64 until = 0;  // SDL_GetTicks ms
    };
    std::vector<NetNotice> netNotices_;
    std::string netBanner_;  // persistent: desync / game over
    // Mesh / delay / pause rules / saves (session_net.cpp): Tab shows the players with their ping; a stamped save
    // is written by every peer after the same tick; the replay of the game is written when it ends.
    bool netBoard_ = false;
    void drawNetBoard(Ui& ui);
    void writeNetSave(int asker);
    void writeNetReplay();
    std::vector<std::uint8_t> netStartWorld_;  // a resumed save: its world section (the replay's start)
    std::uint32_t netStartWorldVersion_ = 0;
    // The replay viewer (session_replay.cpp): speed (index into kReplaySpeeds; 0 = paused), reveal, the end.
    std::shared_ptr<game::Replay> replay_;
    std::unique_ptr<game::ReplayPlayer> replayPlayer_;
    int replaySpeed_ = 3;
    bool replayReveal_ = false;
    bool handleReplayEvent(const SDL_Event& e);
    void drawReplayBar(Ui& ui);
    double replaySpeedFactor() const;
    bool chatOpen_ = false;
    std::string chatText_;
    bool ruleExtendedQueue() const;
    bool ruleAttackMove() const;
    bool rulePatrol() const;
    bool ruleBuildPlans() const;  // build plans (game/build_plans.cpp): Extended queue; multiplayer: the lobby rule
    void buildingIconClick(int type);  // the sidebar's BuildBuilding: start / resume, or plan the one in production
    void drawBuildPlans(const game::World& world);  // the side's planned buildings on the ground  // patrol orders (W): with attack-move; multiplayer: also the lobby's Patrol rule
    bool ruleCheats() const;
    bool ruleTacticalPause() const;
    int ruleTicksPerSecond() const;
    // The outcome for the local viewer (multiplayer: its own side's).
    game::GameEnd myEndState() const;
    void cycleViewSide();  // F9 (multiplayer, all human sides local): show the next human side
    int placingType_ = -1;  // building type being placed (cursor footprint), -1 = none
    int groupFlashGrp_ = -1;
    Uint64 groupFlashMs_ = 0;
    int groupTrackSide_ = -1;
    std::uint32_t groupTrackTick_ = 0;
    struct GroupSlotSample {
        int group = 0;  // 0 = none, 1..10
        std::uint32_t bornTick = 0;
        int health = 0;
    };
    std::vector<GroupSlotSample> groupSlotSamples_;
    std::array<std::int64_t, 10> groupLastHp_{};
    std::array<int, 10> groupLastCount_{};
    std::array<Uint64, 10> groupHitMs_{};
    struct PlacementFlash {
        int tx = 0, ty = 0;
        std::uint32_t mask = 0;
        Uint64 sinceMs = 0;
    } placementFlash_;
    struct WallStamp {
        int tx = 0, ty = 0;
        bool placedNow = false;
        Uint64 sinceMs = 0;
    };
    std::vector<WallStamp> wallStamps_;
    struct LogLine {
        std::string text;
        std::uint32_t until;
        Uint64 bornMs = 0;
    };
    std::vector<LogLine> messageLog_;  // mission messages, shown ~400 ticks like the original
    double tickAccumulator_ = 0;  // model ticks owed (fraction = interpolation alpha)
    Uint64 netWaitSinceNs_ = 0, netWaitTotalNs_ = 0;
    Uint64 last_ = 0;             // SDL_GetTicksNS of the previous update
    double fixedStep_ = 0;        // --record: fixed frame step (s), 0 = real time
    bool lightPrefetch_ = false;  // touch profiles: art prefetch only for the view (SpriteCache budget)
    double cameraMoveT_ = 0;      // D2K_CAMERA_MOVE: seconds into the move
    std::uint64_t artPrefetchFrame_ = 0;  // render(): every few frames the world's art groups are queued
    float artPrefetchCamX_ = 0, artPrefetchCamY_ = 0;  // the camera at the last queueing (scroll-ahead prefetch)
    void applyCameraMove(double dt);
    void applyDemoClicks(double dt);  // D2K_DEMO_CLICKS (recordings, debug)
    double demoClickT_ = 0;
    // (mutable: the const picking helpers move the units to their drawn positions for a moment)
    mutable render::MotionInterpolator motion_;
    render::SmoothDrive drive_;  // Smooth driving (Settings::smoothDriving): drawn vehicle paths / facings
    // Smooth camera (Settings::smoothCamera; render/camera_smooth.hpp): inertia, eased zoom, glides.
    render::CameraSmoother camSmooth_;
    bool smoothCam() const { return settings_.smoothCamera; }
    bool touchPanning_ = false;
    render::ControlGroups groups_;  // Ctrl+N / N (multiplayer: this player's own, outside the World)
    int lastGroupCard_ = 0;      // Require both presses of a double-click on the same card.
    int lastGroupKey_ = -1;      // Smooth camera: a control group key pressed twice centres on the group
    Uint64 lastGroupKeyNs_ = 0;
    // Minimap jumps / group centring: a short glide when near (Smooth camera, 2D), else a cut.
    void glideViewOn(float wx, float wy);
    // The units' drawn positions (render::MotionInterpolator::applyDrawn) while picking with them:
    // what is on screen is what gets selected (Enhanced / 3D).
    struct DrawnScope;
    bool pickDrawn() const { return appliedGraphics_ != Settings::Graphics::Original && settings_.smoothMotion; }
    void applyCameraSmoothing(double dt, float wantX, float wantY);
    void applyDemoInput(double dt);  // D2K_DEMO_INPUT (recordings, debug)
    double demoInputT_ = 0;
    std::uint8_t demoKeys_ = 0;      // D2K_DEMO_INPUT: held arrows (1 left, 2 right, 4 up, 8 down)
    std::FILE* cameraLog_ = nullptr; // D2K_CAMERA_LOG: per-frame camera CSV
    double cameraLogT_ = 0;
    // "Vehicle animation: Modern" (render-only hull motion, render/vehicle_motion.hpp); its clock in
    // game ticks (+ the fraction of the next one) as the effects' (-1 = restart).
    std::unique_ptr<render::VehicleMotion> vehicleMotion_;
    double vmClock_ = -1;
    // Wildlife (Settings::wildlife; render/wildlife.hpp): render-only animals; updateWildlife advances them for the
    // frame (view = the map rectangle seen, night = the lamps' strength, frameDt = real seconds since the last
    // frame) and returns them, nullptr when off. wildClock_: their clock (real seconds the battle has run).
    std::unique_ptr<render::Wildlife> wildlife_;
    double wildClock_ = 0;
    std::uint32_t wildTicks_ = 0;
    const render::Wildlife* updateWildlife(const game::World& w, const float view[4], float night, float frameDt);
    // Layout of the current frame.
    int outW_ = 0, outH_ = 0, viewW_ = 0, viewH_ = 0;
    float ppp_ = 1;  // output pixels per window point (layout(); >1 at Render resolution: Full on Retina)
    int drawW_ = 0;  // drawn battlefield width: viewW_, or the whole window under a translucent panel  // outW_/outH_: the window's output pixels
    // Original graphics: the frame (battlefield + original UI) is drawn into classicTarget_ at
    // the game resolution (Settings::resolution) and scaled into present_ (window pixels).
    SDL_Texture* classicTarget_ = nullptr;
    // Enhanced minimap off: house logo fade-in counter (DAT_0051647c); starts faded in, fades in
    // again whenever the radar goes off.
    int radarFade_ = 0x41;
    int gameW_ = 640, gameH_ = 400;
    SDL_FRect present_{};
    void toGame(float& x, float& y) const;      // window output pixels -> game pixels
    void toGameEvent(SDL_Event& e) const;       // the same for a mouse event's coordinates
    SDL_FRect minimapArea_{};
    SDL_FRect threatArrowRect_{};
    int prevRadarOn_ = -1;
    Uint64 radarBootMs_ = 0;
    Uint64 minimapJumpMs_ = 0;
    float minimapJumpWx_ = 0.0f, minimapJumpWy_ = 0.0f;
    int lastIdleHarvCount_ = 0;
    Uint64 idleHarvPopMs_ = 0;
    int lastIdleArmyCount_ = 0;
    Uint64 idleArmyPopMs_ = 0;
    struct UnitLocator {
        int side = -1;
        int index = -1;
        std::uint32_t bornTick = 0;
        Uint64 sinceMs = 0;
    } unitLocator_;
    Uint64 tacticalToggleMs_ = 0;
    bool tacticalWasPaused_ = false;
    struct SellingTrack {
        int index = -1;
        int tileX = 0, tileY = 0;
        int type = -1;
        float wx = 0.0f, wy = 0.0f;
        int refund = 0;
    };
    int sellingTrackSide_ = -1;
    std::vector<SellingTrack> sellingTracked_;
    struct SellPopup {
        float wx = 0.0f, wy = 0.0f;
        int refund = 0;
        Uint64 sinceMs = 0;
    };
    std::vector<SellPopup> sellPopups_;
    struct BuildingBanner {
        float wx = 0.0f, wy = 0.0f;
        std::string text;
        bool isUpgrade = false;
        Uint64 sinceMs = 0;
    };
    int bannerTrackSide_ = -1;
    std::array<std::uint8_t, formats::kMaxBuildingTypes> lastUpgrades_{};
    std::array<int, formats::kMaxBuildingTypes> lastPrimaryByGroup_{};
    std::vector<BuildingBanner> buildingBanners_;
    struct WormSeismic {
        float wx = 0.0f, wy = 0.0f;
        int side = -1;
        Uint64 sinceMs = 0;
    };
    std::vector<WormSeismic> wormSeismics_;
    int factoryTrackSide_ = -1;
    bool prevYardReady_ = false;
    std::uint32_t lastFactorySpawnTick_ = 0;
    struct FactoryFlash {
        int index = -1;
        Uint64 flashMs = 0;
    };
    std::vector<FactoryFlash> factoryFlashes_;
    void resetPresentationTrackers();
    Uint64 pauseOpenMs_ = 0;
    SDL_FRect idleHarvRect_{};
    int idleHarvCursor_ = -1;
    SDL_FRect specialPillRect_{};
    int specialPillBeh_ = -1;
    bool specialPillReady_ = false;
    bool specialPillStarport_ = false;
    bool prevSpecialReady_ = false;
    Uint64 specialReadyMs_ = 0;
    std::string specialReadyBanner_;
    SDL_FRect idleArmyRect_{};
    int idleArmyCursor_ = -1;
    struct CamBookmark {
        bool set = false;
        float wx = 0, wy = 0;
    };
    std::array<CamBookmark, 4> camBookmarks_{};
    std::string toastText_;
    Uint64 toastSinceMs_ = 0;
    Uint64 toastUntilMs_ = 0;
    render::RadarAlarm radarAlarm_;
    render::AlertLog alertLog_;
    struct KillPopup {  // not original: a rising "+N" over a unit / building of the player that destroyed something
        int idx = -1, type = -1;  // the killer's slot and type (a reused slot holds another type: not followed)
        bool building = false;
        float x = 0, y = 0;  // world pixels (the killer's last known position)
        Uint64 ms = 0;       // the latest kill merged into it
        int count = 1;
    };
    std::vector<KillPopup> killPopups_;
    struct Promotion {  // not original: a ranked-up unit's flash (World::promotionEvents)
        int unit = -1, rank = 1, type = -1;
        float x = 0, y = 0;
        Uint64 ms = 0;
    };
    std::vector<Promotion> promotions_;
    std::uint32_t lastPromotionTick_ = 0;
    std::uint32_t lastKillTick_ = 0;
    std::array<SDL_FRect, render::AlertLog::kMax> alertRows_{};  // drawn rows (screen), alertRowN_ of them
    std::array<int, render::AlertLog::kMax> alertRowRef_{};      // the alertLog_ entry of each row
    int alertRowN_ = 0;
    // Mouse interaction state: left = select (click or box), right = order (click) or pan (drag).
    bool dragging_ = false, rightMoved_ = false, leftDown_ = false, minimapDrag_ = false;
    float rightPressX_ = 0, rightPressY_ = 0;  // where the right button went down (click vs drag tolerance)
    float leftX_ = 0, leftY_ = 0, mouseX_ = -10000, mouseY_ = -10000;  // map coordinates (below mapTop_)
    float leftWX_ = 0, leftWY_ = 0;  // the selection box start on the ground (world px; refreshBoxAnchor)
    bool paused_ = false;
    bool tacticalPaused_ = false;  // Settings::tacticalPause: the battle stopped, input live (tacticallyPaused)
    void drawTacticalPauseMark(float cx, float y, float scale);  // the "PAUSED" mark centred on cx
    bool pauseOpened_ = false;  // reset the menu focus on the next pause frame
    bool pauseOptions_ = false; // pause menu shows the in-game options page
    float pauseOptionsScroll_ = 0;  // its rows scroll when the window is too small
    bool liveAdjust_ = false;   // the options page is in its live adjust mode (drawLiveAdjust)
    struct LiveAdjustValues {
        int brightness = 0, contrast = 0, gamma = 100, saturation = 0;
        bool naturalGrade = false;
        Settings::EffectsIntensity effectsIntensity = Settings::EffectsIntensity::Clean;
    } liveAdjustStart_;         // the values when the mode opened (its Reset)
    int pauseSlots_ = 0;        // pause menu shows the save (1) / load (2) slot page
    bool pauseBriefing_ = false;   // pause menu shows the mission briefing page
    bool briefingBuilt_ = false;
    float briefingScroll_ = 0;
    std::string briefingHeading_, briefingText_;  // UTF-8 (RECAP: "Mission 1", then the IG_ text)
    std::vector<SaveSlot> slots_;
    int slotSel_ = 0, loadSlot_ = -1;
    float slotScroll_ = 0;
    std::string slotStatus_;    // "Saved to slot 3" / error text on the slot page
    Uint64 endSeenAt_ = 0;  // SDL ticks when the game end was first drawn
    // Cheats page (platform/cheat_menu.hpp): Ctrl+Shift+C or the pause menu; its spawn
    // placement mode takes battlefield clicks while active.
    std::unique_ptr<CheatMenu> cheatMenu_;
    bool cheatsOpen_ = false, cheatsFromPause_ = false;
    void openCheats(bool fromPause);
    void drawCheats(Ui& ui);
    std::unique_ptr<InGamePages> pages_;  // original in-game pages (created on first use)
    std::string pendingPage_;   // screenshot: page to open instead of the menu
    bool replayShown_ = false;  // REPLAY_MISSION prompt opened for this game end
    SessionResult result_ = SessionResult::None;
    std::string musicRequest_;
};

// UI_ENG.R16 banner frames ("MISSION ACCOMPLISHED" 133x31, "MISSION FAILED" 67x31).
constexpr int kWonBannerFrame = 49, kLostBannerFrame = 50;

}  // namespace d2k::platform
