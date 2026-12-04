#pragma once
// Draws a Scenario: terrain tiles, then buildings and units from DATA.R16.

#include "formats/templates.hpp"
#include "game/scenario.hpp"
#include "game/world.hpp"
#include "render/control_groups.hpp"
#include "render/effect_anchors.hpp"
#include "render/effects.hpp"
#include "render/lighting.hpp"
#include "render/health_trail.hpp"
#include "render/sprites.hpp"
#include "render/storm_gusts.hpp"
#include "render/storm_lightning.hpp"
#include "render/tileset.hpp"

#include <memory>
#include <vector>

struct SDL_Renderer;
struct SDL_FPoint;
struct SDL_Texture;

namespace d2k::render {

class Effects;
class MuzzleTips;
class VehicleMotion;
class SoftShroud;
class ShroudHaze2D;
class WindLayer;
class Wildlife;
class WildlifeSprites;
class TtfFont;
class SceneLights;
class Bloom;
class OrderFeedback;
class Hdr;
struct SceneLight;

struct Camera {
    float x = 0, y = 0;  // world pixels at the top-left of the view
    float zoom = 1.0f;
};

// Something that draws the terrain instead of the tile atlas (Graphics: Enhanced, "Terrain:
// Designed": render3d/terrain_bake.*). The terrain damage decals and everything else stay
// MapRenderer's.
class TerrainLayer {
public:
    virtual ~TerrainLayer() = default;
    // Draws the view's terrain with the tiles' screen mapping; false = draw the tiles instead.
    virtual bool drawTerrain(SDL_Renderer* r, const Camera& cam, int viewW, int viewH) = 0;
    // Where map cell (cx, cy) is in the layer's own textures for a view at `zoom` (the sharpest copy minified at
    // most 2x; never the zoomed-in detail): for the ground beyond the map (MapRenderer::drawBeyondGround), which
    // mirrors the map's edge cells. False = not available (the tiles are used).
    virtual bool cellSource(int cx, int cy, float zoom, SDL_Texture*& tex, SDL_FRect& src) const {
        (void)cx, (void)cy, (void)zoom, (void)tex, (void)src;
        return false;
    }
};

class MapRenderer {
public:
    MapRenderer(SDL_Renderer* r, TileAtlas& atlas, SpriteCache& sprites, const formats::Templates& templates);
    void setAtlas(TileAtlas& atlas) { atlas_ = &atlas; }

    // Terrain + live objects from the world; misc markers from the scenario.
    void draw(const game::World& w, const game::Scenario& s, const Camera& cam, int viewW, int viewH);
    bool showMarkers = false;  // player starts / worm spawners / blooms as debug markers
    bool showShroud = true;
    // Enhanced "Terrain: Designed": drawn instead of the tiles when set (nullptr = the tiles).
    TerrainLayer* terrainLayer = nullptr;
    // Enhanced "Soft" shroud (render/soft_shroud.hpp) instead of the original edge pieces.
    // Always false in the Original graphics mode.
    bool softShroud = false;
    // Soft shroud reveal dissolve (SoftShroud::setFrame): this frame's real seconds and whether
    // newly revealed cells fade in (false: at once).
    float shroudFadeDt = 0;
    bool shroudFade = false;
    // "Shroud look: Sandstorm" (render/shroud_haze.hpp; with softShroud only, Enhanced only): the soft shroud's mask
    // drawn as an opaque drifting dust haze instead of black.
    bool sandstormShroud = false;
    // "Storm lightning" (Settings::stormLightning; render/storm_lightning.hpp): rare soft flashes deep inside it.
    bool stormLightning = true;
    int playerSide = 0;  // own cloaked units shimmer, enemy cloaked units are invisible
    // Selection overlay: false = modern brackets + bar (default), true = the original
    // bar/bracket/pip images from DATA.R16 (BlitVehicles 0x428e30), also for buildings.
    bool classicSelection = false;
    // Enhanced (classicSelection off): health bars. 0 Selected (selected units and buildings
    // only), 1 Damaged (also buildings below full health), 2 Always (every building and unit).
    // A selected building always shows corner brackets and its bar.
    int healthBars = 2;
    bool repairHealthBars = false;  // show the local army while choosing a repair target
    bool allHealthBarsHeld = false;  // temporary Alt overlay, also in Original graphics
    // Enhanced (Settings::groupNumbers): own units' control-group badges. 0 off, 1 selected units,
    // 2 every grouped unit; drawn with groupFont (the UI's Play font; nullptr = none).
    int groupNumbers = 0;
    TtfFont* groupFont = nullptr;
    int flashGroup = -1;
    float flashGroupStrength = 0.0f;
    // The local player's control groups (badges and the original group digit); nullptr = Unit::groupId.
    const ControlGroups* groups = nullptr;
    int groupOf(const game::Unit& u) const { return groups ? groups->groupOf(u) : u.groupId; }
    // Infantry size (Settings::infantryScale, ROADMAP 0.0.4; Enhanced only, 1 in the Original mode): infantry
    // sprites drawn this much bigger about the soldier's feet (kInfantryFootY under the unit position); the
    // selection box, health bar and group badge follow (infantryBox). Render only.
    float infantryScale = 1.0f;
    // The soldier's ground contact below the unit position (world px): the pivot the infantry scale grows about,
    // so the feet stay where they were and the figure grows upwards.
    static constexpr float kInfantryFootY = 4.0f;
    // The selection box round a soldier at (ax, ay) (world px) drawn at scale s: its centre and half size.
    static void infantryBox(float ax, float ay, float s, float& cx, float& cy, float& half) {
        cx = ax;
        cy = ay + kInfantryFootY * (1 - s);
        half = 9.0f * s;
    }
    // Enhanced "Modern" effects (render/effects.hpp): particles, glows, treads, shake, smooth
    // turning. Off = the original presentation (always off in the Original graphics mode).
    void setModernEffects(bool on);
    bool modernEffects() const { return effects_ != nullptr; }
    // 3D mode: advance the effects without drawing the 2D map (viewCam: the ground rectangle the
    // 3D view covers, for the emitters' culling); the 3D renderer draws effects() in world space.
    void updateEffects(const game::World& w, const Camera& viewCam, int viewW, int viewH);
    const Effects* effects() const { return effects_.get(); }
    Effects* effects() { return effects_.get(); }
    // Game clock for the effects (gameTicks + fraction of the next tick), set every frame before
    // draw(); effects advance by its difference (paused = no change = frozen).
    void setEffectClock(double ticks) { effectClock_ = ticks; }
    void resetEffects();
    // Art preparation off the main thread (SpriteCache::setPrefetchGroups): the art groups of the
    // templates, then (each call) the groups of every unit / building in the world for its house.
    void enableArtPrefetch();
    // view (world px x0, y0, x1, y1; nullptr = everything): only the objects there (touch profiles).
    void prefetchArt(const game::World& w, const float* view = nullptr);
    int effectParticles() const;
    // Time of day / Modern lighting (render/lighting.hpp; Enhanced only, nullptr = none - always
    // in the Original mode): the grade over the battlefield before the lights (the baked terrain
    // was lit for it, render3d/terrain_bake.*), the lamps (render/scene_lights.*, updated by the
    // session), and bloom (render/bloom.*; the map is then drawn into an offscreen copy first).
    const SceneLight* lighting = nullptr;
    float lightingGrade[3] = {1, 1, 1};
    SceneLights* sceneLights = nullptr;
    // A rendered art pack's model anchors (render/weld_fx.hpp, fx_weld): a working building whose
    // pack art has them shows weld flashes there instead of the original overlay. nullptr = none.
    const EffectAnchors* packAnchors = nullptr;
    Bloom* bloom = nullptr;
    // HDR rendering (Settings::hdr, render/hdr.*; with the bloom path only): the offscreen copy is
    // half-float and goes back through the tone map. nullptr = the 8-bit path.
    Hdr* hdr = nullptr;
    // "Vehicle animation: Modern" (render/vehicle_motion.hpp; Enhanced only, nullptr = the original
    // rigid sprites): ground vehicles drawn with their hull pose - a small shear / offset of the
    // body and turret sprites, the turret pushed back on firing. The shadow stays on the ground.
    const VehicleMotion* vehicleMotion = nullptr;
    // Order feedback (render/order_feedback.hpp): the original's cursor puffs, drawn when
    // classicSelection is on (Graphics: Original), after the projectiles and before the shroud.
    const OrderFeedback* orderFeedback = nullptr;
    // Enhanced 2D wind (render/wind_layer.hpp; docs/enhanced-graphics.md "Dust haze and sand drift"; set per
    // frame by the session, always false in the Original mode): the dust haze's soft shadows drifting over the map
    // (Settings::dustHaze) and rare gusts of sand drift over the open sand (Settings::sandDrift).
    bool dustHaze2d = false;
    bool sandDrift2d = false;
    // Wildlife (render/wildlife.hpp; Settings::wildlife, set per frame by the session, nullptr = none - always in the
    // Original mode): the animals on the ground before the objects, the flyers after the projectiles (both under the
    // time of day's grade), as sprites rasterised from their meshes (WildlifeSprites). wildlifeSun: towards the sun
    // (x east, y up, z south) for their shading and shadows.
    const Wildlife* wildlife = nullptr;
    float wildlifeSun[3] = {-0.45f, 0.75f, -0.48f};
    // Where the view's own sun casts its shadows at Day (compass degrees: the Designed bake / no bake south-east
    // 135, the faithful bake north-east 58; set by the session): the silhouette shadows' base direction
    // (render::spriteShadowWarp), so buildings, units and the baked cliffs are lit by one sun.
    float shadowBaseBearing = 135.0f;
    ~MapRenderer();

private:
    // A unit coordinate (16.16) in world pixels for drawing. Original graphics: whole pixels
    // (fixToPixel, like the original blitter; classicSelection is set exactly in that mode).
    // Enhanced: the exact sub-pixel position, so blit() rounds once on the *screen* grid, as the
    // terrain does (a world-pixel floor first made a zoomed unit advance 2,2,2,4 px per frame -
    // a visible stutter - and its overlays round differently from the sprite).
    float unitPx(std::int32_t fix) const {
        return classicSelection ? float(game::fixToPixel(fix)) : float(fix) / 65536.0f;
    }
    void drawTerrain(const game::World& w, const Camera& cam, int viewW, int viewH);
    void drawBuildingBase(const game::World& w, const game::Building& b, const Camera& cam);
    // Returns the main image drawn (for the selection box), or nullptr.
    const Sprite* drawBuilding(const game::World& w, const game::Building& b, const Camera& cam);
    // Modern effects: a dying building's art in sinking, leaning, charred pieces (whole: one piece
    // at the average sink, for turret barrels).
    void drawCollapsed(const Sprite& sp, float worldX, float worldY, const Camera& cam, const Effects::CollapseLook& cl,
                       bool whole);
    // Modern build-up of redesigned buildings (render/buildup_fx.hpp).
    bool packBuildup(const game::World& w, const game::Building& b);
    float deathAge(const game::World& w, const game::Building& bld) const;
    float buildupTickFrac(const game::World& w) const;
    float buildupCut(const Sprite& sp, float worldY, float baseY, const Camera& cam, float p) const;
    // Sets the building's look for the calls below (seed, reveal, footprint, terrain colour).
    void prepareBuildup(const game::World& w, const game::Building& b, float p);
    void blitBuildup(const Sprite& sp, float worldX, float worldY, const Camera& cam, float cutS);
    // pass 0: the ground stain (before the art); pass 1: the rock heap, dust puffs and sparks (after it).
    void drawBuildupRubble(const game::Building& b, float x0, float x1, float cutS, const Camera& cam, float p, int pass);
    struct BuildupLook {
        std::uint32_t seed = 0;
        float reveal = 0, artHeight = 0;
        float sand[3] = {0.78f, 0.63f, 0.44f};
        float fx0 = 0, fy0 = 0, fx1 = 0, fy1 = 0;  // footprint (world px)
    } buildup_;
    SDL_Texture* rockTex_ = nullptr;
    SDL_Texture* puffTex_ = nullptr;
    void drawUnit(const game::World& w, const game::Unit& u, const Camera& cam);
    // Modern effects + "Vehicle wrecks": the charred hulks of destroyed vehicles (Effects::vehicleHulks), under the
    // live objects (docs/enhanced-graphics.md "Vehicle wrecks").
    void drawHulks(const game::World& w, const Camera& cam);
    struct CharMod { float shade = 1, ember = 0, alpha = 1; } char_;  // Blend::Char's look
    void drawSelection(const game::World& w, const game::Unit& u, const Camera& cam);
    void drawHealthBars(const game::World& w, const Camera& cam);
    void drawPipRow(float x, float y, float w, float h, int filled, int n, float z);
    void drawBar(float x, float y, float w, float h, float frac, float trailFrac = 0.0f, bool criticalPulse = false);
    HealthTrailCache healthTrail_;
    struct SelectSnap {
        Uint64 sinceMs = 0;
        std::uint32_t seenFrame = 0;
    };
    std::unordered_map<std::uint64_t, SelectSnap> selectSnaps_;
    std::uint32_t selectSnapFrame_ = 0;
    void drawClassicUnitSelection(const game::World& w, const game::Unit& u, const Camera& cam);
    void drawClassicBuildingSelection(const game::World& w, const game::Building& b, const Sprite* main,
                                      const Camera& cam);
    void drawClassicBox(int x0, int y0, int hbSize, std::int32_t hp, std::int32_t maxHp, const Camera& cam);
    void drawPips(int x0, int y, int filled, int total, const Camera& cam);
    void drawParticles(const game::World& w, const Camera& cam, int viewW, int viewH);
    void drawDecals(const game::World& w, const Camera& cam, int x0, int y0, int x1, int y1);
    void drawMarker(const game::MapObject& o, const Camera& cam);
    // Subtract / Brighten / RedTint / GreenTint draw SpriteCache::getIntensity sprites.
    // Char: darkened by char_.shade, an ember glow added (char_.ember), faded by char_.alpha (vehicle hulks).
    enum class Blend { Normal, Additive, Half, Flash, Silhouette, Subtract, Brighten, RedTint, GreenTint, Char };
    // degrees != 0: rotated clockwise about the world point (pivotX, pivotY) (Modern effects).
    void blit(const Sprite& sp, float worldX, float worldY, const Camera& cam, Blend mode = Blend::Normal,
              float degrees = 0, float pivotX = 0, float pivotY = 0);
    // A unit sprite whose frame offset is relative to the unit position (anchorX, anchorY);
    // rotated (Modern effects) about the anchor.
    void blitUnit(const Sprite& sp, float anchorX, float anchorY, const Camera& cam, Blend mode = Blend::Normal,
                  float degrees = 0);
    void blitScreen(const Sprite& sp, float sx, float sy, float zoom, Blend mode, float degrees, SDL_FPoint centre);
    void drawExplosions(const game::World& w, const Camera& cam, bool high);
    void drawCursorPuffs(const Camera& cam);
    void drawBullets(const game::World& w, const Camera& cam);
    void drawFlyers(const game::World& w, const Camera& cam, int pass);  // 0x42a5d0 pass 0 / 1
    // The sonic shot's lens (Image__SetLensImage 0x42ada0, bullet flag 0x800): fills lensTex_ with
    // the already drawn frame under the frame's square (top-left at screen point sx, sy, size
    // `size` screen pixels) bent through the lens table. Returns false if nothing is to be drawn.
    bool buildLens(const formats::R16Frame& f, float sx, float sy, int size);
    std::vector<std::uint32_t> lensImage_;  // the projectile TImage SetLensImage writes into (16x16)
    std::vector<std::uint32_t> lensScratch_;
    SDL_Texture* lensTex_ = nullptr;
    int lensTexSize_ = 0;
    // Weld flashes at a redesigned building's fx_weld anchors (render/weld_fx.hpp); true if drawn.
    bool drawWeldFlashes(const game::World& w, const game::Building& b, const Camera& cam);
    // Working lamps / launch flame at fx_work* / fx_launch* anchors (render/weld_fx.hpp).
    void drawWorkLamps(const game::World& w, const game::Building& b, const Camera& cam);
    SDL_Texture* weldTex_ = nullptr;
    std::vector<EffectAnchor> weldTmp_;
    void drawShroud(const game::World& w, const Camera& cam, int viewW, int viewH);
    SDL_Texture* shroudTexture(int frame);
    std::vector<SDL_Texture*> shroudTex_;  // subtractive edge pieces, index = shroud byte
    int decalJitterX_[16] = {}, decalJitterY_[16] = {};  // 0x503f88 / 0x502ed8
    bool decalJitterInit_ = false;

    // Sonic heat haze (Modern effects): while a beam is on, the map up to the projectiles is drawn
    // into hazeTex_, copied to the target and bent along the beams (Effects::buildHaze).
    SDL_Texture* hazeTex_ = nullptr;
    std::vector<SDL_Vertex> hazeV_;
    std::vector<int> hazeI_;
    // Bloom: the battlefield up to the lights is drawn into sceneTex_ (view size), copied to the
    // target, and its bloom added.
    SDL_Texture* sceneTex_ = nullptr;
    bool sceneHdr_ = false;  // sceneTex_ is the half-float HDR target
    std::vector<SDL_Vertex> collapseV_;
    std::vector<int> collapseI_;

    std::unique_ptr<Effects> effects_;
    std::unique_ptr<SoftShroud> soft_;
    std::unique_ptr<ShroudHaze2D> haze2d_;  // Sandstorm shroud (render/shroud_haze.hpp)
    double hazeClock_ = -1;                 // its clock (real s, wrapped hourly; < 0: not started)
    StormLightning lightning_;              // its lightning
    StormGusts gusts_;                      // the small gusts at its end
    std::unique_ptr<WindLayer> wind_;
    std::unique_ptr<WildlifeSprites> wild2d_;
    double effectClock_ = -1, lastClock_ = -1;
    // Emission layers of the buildings drawn this frame (art pack .glow.png; docs/enhanced-graphics.md
    // "Emission"): queued by blitScreen while glowK_ > 0, added after the time of day's grade.
    // Sprite shadows that follow the sun (Modern lighting, render::spriteShadowWarp; set per frame in
    // draw()). The object being drawn sets its ground contact point and half footprint (screen px)
    // with ShadowPivotScope; blitScreen / blitBuildup then warp its shadow layers around it.
    SpriteShadowWarp shadowWarp_;
    struct ShadowPivot { bool on = false; float x = 0, y = 0, hw = 0, hh = 0; } shadowPivot_;
    struct ShadowPivotScope {
        ShadowPivot& p;
        ShadowPivotScope(ShadowPivot& pv, const Camera& cam, float wx, float wy, float hw, float hh);
        ~ShadowPivotScope() { p.on = false; }
    };
    // The shadow mask t (drawn at dst; rows from v0 of the texture down; rotated by degrees about
    // dst + centre like the sprite) warped by shadowWarp_ around shadowPivot_.
    void drawShadowWarped(SDL_Texture* t, float x, float y, float w, float h, float v0, float degrees, float cx, float cy,
                          bool rendered3d);
    std::vector<SDL_Vertex> shadowV_;
    std::vector<int> shadowI_;
    // Units drawn from 3D-rendered pack frames cast their silhouette (shadowWarp_.silhouette > 0;
    // docs/enhanced-graphics.md "Sun-following sprite shadows"). drawUnit fills this from the body frame
    // (screen px): the ground line yB (its lowest opaque row), rho = the share of the screen rise above
    // it that is ground depth (the rest is height), the cast vector v and the footprint's extent
    // [mn, mx] along v's direction (vx, vy unit). packShadowK_ weights the pack's own (warped) shadow
    // meanwhile: 1 - the silhouette's share.
    struct SilhouetteShadow { float yB = 0, rho = 1, vx = 0, vy = 0, ux = 0, uy = 0, mn = 0, mx = 1; } silhouette_;
    float packShadowK_ = 1;
    void drawSilhouetteShadow(const Sprite& sp, float anchorX, float anchorY, const Camera& cam, float degrees);
    // The silhouettes as a true sweep (owner 2026-11-25, "the tank looks like floating"): the footprint
    // drawn at every step along v into silMask_ (view size, alpha = coverage, max-blended so the copies
    // and neighbouring units never add up), which then - blurred - darkens the view once, before the sorted
    // list. Since 2026-11-26 the mask holds every caster of the list: vehicles, buildings, infantry.
    // Direct: drawUnit draws the old stretched mesh itself (fallback: no mask under a render scale; buildings
    // then keep the pack's warped shadow); Collect: drawUnit / drawBuilding only put their silhouette into the
    // mask; Skip: they draw the object without it (already in the mask), the pack's own shadow layer faded.
    enum class SilMode { Direct, Collect, Skip } silMode_ = SilMode::Direct;
    SDL_Texture* silMask_ = nullptr;
    SDL_Texture* silBlur_ = nullptr;  // the mask blurred at half size (SpriteShadowWarp::soft), composited instead
    void sweepSilhouette(const Sprite& sp, float anchorX, float anchorY, const Camera& cam, float degrees);
    // One shadow model for everything that stands in the sorted list (owner 2026-11-26; docs/enhanced-graphics.md
    // "One shadow model"): a building's sweep - the frame at world (worldX, worldY), each column squeezed towards
    // its own base (Sprite::baseLine) to the footprint (footDepth world px deep on the screen), swept by its
    // height x SpriteShadowWarp::cast x grow (build-up, collapse); a standing soldier's figure laid on the ground
    // from his feet along the cast direction.
    void sweepBuildingSilhouette(const Sprite& sp, float worldX, float worldY, const Camera& cam, float footDepth, float grow);
    void projectSilhouette(const Sprite& sp, float anchorX, float anchorY, const Camera& cam, float beta);
    // The hull pose of the unit being drawn (drawUnit, vehicleMotion): blitScreen moves every point
    // P of the sprite (not its shadow) by (tx, ty + a (P.x - ax) + b (P.y - ay) + c), screen px.
    // drawUnit: the infantry scale of the unit being drawn (blitUnit grows its frames about the feet; 1 = as is).
    float unitScale_ = 1.0f;
    struct BodyWarp { bool on = false; float a = 0, b = 0, c = 0, tx = 0, ty = 0, ax = 0, ay = 0; } warp_;
    // Barrel tips measured on the original sprites, for the Modern effects (render/muzzle_tips.hpp).
    std::unique_ptr<MuzzleTips> muzzleTips_;
    struct GlowDraw { SDL_Texture* tex; float x, y, w, h; float k; };
    std::vector<GlowDraw> glows_;
    float glowK_ = 0;
    // Flyers over lit ground (docs/enhanced-graphics.md "Flyers cover the lights below"): the emission layers
    // and lamps are added over the finished, graded picture, so those of the ground also lit the flyers above
    // them (the star port's lamps through the landing frigate). drawFlyers queues the flyers' own glow layers in
    // airGlows_ (airGlow_); after the ground's glows and lamps the flyer bodies over them are drawn once more
    // (flyerRedraw_: no shadows, only sprites meeting redrawCover_, colour x redrawTint_ = the grade), then the
    // flyers' own glows and lamps.
    std::vector<GlowDraw> airGlows_;
    bool airGlow_ = false, flyerRedraw_ = false, redrawHit_ = false, flyerDrawn_ = false;
    const std::vector<SDL_FRect>* redrawCover_ = nullptr;
    float redrawTint_[3] = {1, 1, 1};
    std::vector<SDL_FRect> coverRects_;
    float buildingGlowK(const game::World& w, const game::Building& b) const;

    SDL_Renderer* r_;
    TileAtlas* atlas_;
    SpriteCache& sprites_;
    const formats::Templates& templates_;
};

}  // namespace d2k::render
