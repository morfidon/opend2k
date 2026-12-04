#include "platform/game_options.hpp"

#include "platform/language.hpp"
#include "platform/settings.hpp"
#include "platform/ui.hpp"
#include "render/art_pack.hpp"
#include "render/ui_text.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

namespace d2k::platform {

namespace {
bool gRenderFullActive = false;
}  // namespace

void setRenderFullActive(bool full) { gRenderFullActive = full; }
bool renderFullActive() { return gRenderFullActive; }

namespace {
bool gHdrRequested = false, gHdrActive = false;
}  // namespace
void setHdrOutputStart(bool requested, bool active) {
    gHdrRequested = requested;
    gHdrActive = active;
}

namespace {
using render::tr;
// Choice values in the current UI language (render/ui_text.hpp).
std::vector<std::string> trList(std::initializer_list<const char*> v) {
    std::vector<std::string> out;
    for (const char* s : v) out.emplace_back(tr(s));
    return out;
}
}  // namespace

// ---- single controls shared by the in-game rows and the Graphics page ----------------------

namespace {

void modeChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    // Original: the 1998 look; Enhanced: the modern 2D presentation; 3D: the Enhanced UI over a
    // 2.5D battlefield (docs/3d-mode.md). Main menu only: a running game keeps its mode.
    // 3D only with an OpenD2K 3D art pack installed (Settings::modelPackInstalled); otherwise the
    // choice offers Original / Enhanced (the "Mode" header names what 3D needs).
    const bool can3d = Settings::modelPackInstalled();
    int gfx = s.threeD() && can3d ? 2 : s.enhanced() ? 1 : 0;
    if (ui.choice(r, tr("Graphics mode"), gfx, can3d ? trList({"Original", "Enhanced", "3D"}) : trList({"Original", "Enhanced"})))
        s.graphics = gfx == 2 ? Settings::Graphics::ThreeD : gfx == 1 ? Settings::Graphics::Enhanced : Settings::Graphics::Original;
}

constexpr const char* kPs1FixedCameraNote = "PS1 models: fixed camera, no turning (made for one view)";

void models3dChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    // What draws units / buildings (docs/3d-models.md): the 3D art pack's models or the PS1 disc's (the types
    // the disc lacks: the original sprites, as in 2D Original).
    int m = static_cast<int>(s.models3d);
    if (ui.choice(r, tr("3D models"), m, trList({"New (art pack)", s.ps1Image.empty() ? "PS1 (no disc)" : "PS1 (disc)"})))
        s.models3d = static_cast<Settings::Models3D>(m);
}

// Graphics: 3D, the infantry (Settings::infantry3d, GitHub issue #6; render only): the art pack's soldier models or
// billboards of the original sprites (as the PS1 models draw them). With the PS1 models the soldiers are sprites
// anyway (the disc has no infantry): the row shows that and has nothing to switch.
void infantry3dChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    if (s.models3d == Settings::Models3D::Ps1) {
        int one = 0;
        ui.choice(r, tr("Infantry"), one, trList({"Sprites (PS1)"}));
        return;
    }
    int v = static_cast<int>(s.infantry3d);
    if (ui.choice(r, tr("Infantry"), v, trList({"Models", "Original sprites"}))) s.infantry3d = static_cast<Settings::Infantry3D>(v);
}

// One row per mode, so it is never a no-op: Original graphics - the game resolution (the
// community high-res patch's GameWidth/Height); Enhanced / 3D - the in-game UI scale.
void resolutionOrScale(Ui& ui, Settings& s, const SDL_FRect& r) {
    if (!s.enhanced()) {
        const auto& choices = Settings::resolutionChoices();
        std::vector<std::string> labels;
        int idx = 0;
        for (std::size_t i = 0; i < choices.size(); ++i) {
            labels.push_back(tr(Settings::resolutionLabel(choices[i])));
            if (choices[i] == s.resolution) idx = int(i);
        }
        if (ui.choice(r, tr("Resolution"), idx, labels)) s.resolution = choices[std::size_t(idx)];
    } else {
        const auto& choices = Settings::uiScaleChoices();
        std::vector<std::string> labels;
        int idx = 0;
        for (std::size_t i = 0; i < choices.size(); ++i) {
            labels.push_back(tr(Settings::uiScaleLabel(choices[i])));
            if (choices[i] == s.uiScale) idx = int(i);
        }
        if (ui.choice(r, tr("UI scale"), idx, labels)) s.uiScale = choices[std::size_t(idx)];
    }
}

// The render resolution (Retina pixels or points; read when the window is created).
void renderChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int rr = static_cast<int>(s.renderResolution);
    const bool pending = s.fullPixelDensity() != renderFullActive();
    if (ui.choice(r, tr(pending ? "Restart to apply" : "Render"), rr, trList({"Auto", "Full", "Half"})))
        s.renderResolution = static_cast<Settings::RenderResolution>(rr);
}

// Art: original pixels, the built-in upscale or an installed art pack (docs/enhanced-graphics.md).
void artChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    // Refreshed when a pack is installed while running (platform/artpack_download.hpp).
    static std::vector<std::string> packs;
    static int packsGen = -1;
    if (packsGen != render::ArtPack::generation()) {
        packs = render::ArtPack::available();
        packsGen = render::ArtPack::generation();
    }
    std::vector<std::string> values = {"original", "upscaled"},
                             labels = {tr(redesignArtPackInstalled() ? "Original" : "Original (no art pack)"), tr("Upscaled")};
    for (const auto& p : packs) {
        values.push_back(p);
        labels.push_back(p);
    }
    int art = 1;
    for (std::size_t i = 0; i < values.size(); ++i)
        if (values[i] == s.artPack) art = int(i);
    if (art == 1 && s.artPack != "upscaled") {  // a pack that is not installed (any more)
        values.push_back(s.artPack);
        labels.push_back(s.artPack + " " + tr("(missing)"));
        art = int(values.size()) - 1;
    }
    if (ui.choice(r, tr("Art"), art, labels)) s.artPack = values[std::size_t(art)];
}

// Fullscreen: the share of the desktop's pixels the game draws at (Settings::fullscreenScale, issue #7).
void fullscreenScaleChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int idx = 0;
    for (int i = 0; i < 4; ++i)
        if (Settings::kFullscreenScales[i] == s.fullscreenScale) idx = i;
    const std::vector<std::string> labels = {tr("Desktop (default)"), "75%", "67%", "50%"};
    if (ui.choice(r, tr("Resolution (fullscreen)"), idx, labels)) s.fullscreenScale = Settings::kFullscreenScales[idx];
}

void effectsChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int fx = s.effects == Settings::Effects::Modern ? 1 : 0;
    if (ui.choice(r, tr("Effects"), fx, trList({"Classic", "Modern"})))
        s.effects = fx == 1 ? Settings::Effects::Modern : Settings::Effects::Classic;
}

// Headlights (docs/3d-mode.md "Headlight beams"): Warm cones (the default) | Natural soft beams with light shafts
// (Modern effects in Enhanced 2D, Reimagined 3D; not part of a preset).
// HIDDEN in 0.0.4 (owner 2026-11-27: Natural looks buggy; back in 0.0.5, docs/ROADMAP.md): not called by any page.
[[maybe_unused]] void headlightsChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = s.headlights == Settings::Headlights::Natural ? 1 : 0;
    if (ui.choice(r, tr("Headlights"), v, trList({"Warm", "Natural"})))
        s.headlights = v == 1 ? Settings::Headlights::Natural : Settings::Headlights::Warm;
}

// The Reimagined ground clutter (docs/3d-mode.md "Ground clutter"; render3d/ground_clutter.*).
void groundDetailChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int gd = static_cast<int>(s.groundDetail);
    if (ui.choice(r, tr("Ground detail"), gd, trList({"Off", "Sparse", "Dense"}))) s.groundDetail = static_cast<Settings::GroundDetail>(gd);
}
// How much of the Modern effects a busy screen gets (render/fx_budget.hpp; not part of any preset).
// The Reimagined atmosphere (docs/3d-mode.md "Dust haze", "Vehicle dust trails", "Placement dust ring"; render only).
void dustRows(Ui& ui, Settings& s, const SDL_FRect& haze, const SDL_FRect& dust) {
    ui.toggle(haze, tr("Dust haze"), s.dustHaze);
    ui.toggle(dust, tr("Ground dust"), s.groundDust);
}

void effectsIntensityChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = static_cast<int>(s.effectsIntensity);
    if (ui.choice(r, tr("Intensity"), v, trList({"Clean", "Balanced", "Cinematic"})))
        s.effectsIntensity = static_cast<Settings::EffectsIntensity>(v);
}

// Render-only hull motion of ground vehicles (render/vehicle_motion.hpp).
void vehicleAnimationChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int va = s.vehicleAnimation == Settings::VehicleAnimation::Modern ? 1 : 0;
    if (ui.choice(r, tr("Vehicle animation"), va, trList({"Original", "Modern"})))
        s.vehicleAnimation = va == 1 ? Settings::VehicleAnimation::Modern : Settings::VehicleAnimation::Original;
}

void healthChoice(Ui& ui, Settings& s, const SDL_FRect& r, const char* label) {
    int hb = static_cast<int>(s.healthBars);
    if (ui.choice(r, tr(label), hb, trList({"Selected", "Damaged", "Always"}))) s.healthBars = static_cast<Settings::HealthBars>(hb);
}

// Control-group number badges on own units (Enhanced / 3D; MapRenderer / Renderer3D group badges).
void groupNumbersChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int g = static_cast<int>(s.groupNumbers);
    if (ui.choice(r, tr("Group numbers"), g, trList({"Off", "Selected", "Always"}))) s.groupNumbers = static_cast<Settings::GroupNumbers>(g);
}

// Infantry drawn smaller / bigger (Settings::infantryScale; Enhanced / 3D, render only - Graphics: Original draws 1x).
void infantrySizeChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    static constexpr int kScales[] = {80, 100, 125, 150};
    int v = s.infantryScale >= 150 ? 3 : s.infantryScale >= 125 ? 2 : s.infantryScale >= 100 ? 1 : 0;
    if (ui.choice(r, tr("Infantry size"), v, trList({"0.8x", "Original", "1.25x", "1.5x"}))) s.infantryScale = kScales[v];
}

void shroudChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int sh = s.shroud == Settings::Shroud::Soft ? 1 : 0;
    if (ui.choice(r, tr("Shroud"), sh, trList({"Classic", "Soft"})))
        s.shroud = sh == 1 ? Settings::Shroud::Soft : Settings::Shroud::Classic;
}

// What covers the unexplored ground (Settings::shroudLook; docs/enhanced-graphics.md "Sandstorm shroud").
void shroudLookChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = s.shroudLook == Settings::ShroudLook::Sandstorm ? 1 : 0;
    if (ui.choice(r, tr("Shroud look"), v, trList({"Black", "Sandstorm"})))
        s.shroudLook = v == 1 ? Settings::ShroudLook::Sandstorm : Settings::ShroudLook::Black;
}

void panelChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int pt = static_cast<int>(s.panelTransparency);
    if (ui.choice(r, tr("Panel transparency"), pt, trList({"Off", "Light", "Medium"})))
        s.panelTransparency = static_cast<Settings::PanelTransparency>(pt);
}

void terrain2dChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int tt = static_cast<int>(s.terrain2d);
    if (ui.choice(r, tr("Terrain"), tt, trList({"Original tiles", "Upscaled", "Designed", "Faithful"})))
        s.terrain2d = static_cast<Settings::Terrain2D>(tt);
}

// The world beyond the map (docs/3d-mode.md "World beyond the map"): Off | Near (a band that fades to dark) | Full.
void surroundChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = !s.mapSurroundings ? 0 : s.mapSurroundingsFull ? 2 : 1;
    if (ui.choice(r, tr("World beyond the map"), v, trList({"Off", "Near", "Full"}))) {
        s.mapSurroundings = v != 0;
        s.mapSurroundingsFull = v == 2;
    }
}

void terrain3dChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int tt = static_cast<int>(s.terrain3d);
    if (ui.choice(r, tr("3D terrain"), tt, trList({"Original tiles", "Designed", "Faithful"})))
        s.terrain3d = static_cast<Settings::Terrain3D>(tt);
}

// Time of day and the lighting style (docs/enhanced-graphics.md "Lighting").
void timeOfDayChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int t = static_cast<int>(s.timeOfDay);
    if (ui.choice(r, tr("Time of day"), t, trList({"Day", "Dawn", "Dusk", "Night", "Cycle"})))
        s.timeOfDay = static_cast<Settings::TimeOfDay>(t);
}
void lightingChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int l = s.lighting == Settings::Lighting::Modern ? 1 : 0;
    if (ui.choice(r, tr("Lighting"), l, trList({"Classic", "Modern"})))
        s.lighting = l == 1 ? Settings::Lighting::Modern : Settings::Lighting::Classic;
}

// Quality (docs/enhanced-graphics.md "Quality"): the Low / Medium / High shortcut, HDR rendering,
// MSAA and anisotropic filtering (3D), the HDR / EDR display output.
void qualityChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int q = static_cast<int>(s.quality());
    if (ui.choice(r, tr("Quality"), q, trList({"Low", "Medium", "High", "Custom"})) && q < 3)
        s.applyQuality(static_cast<Settings::Quality>(q));
}
void msaaChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int m = s.msaa >= 4 ? 2 : s.msaa >= 2 ? 1 : 0;
    if (ui.choice(r, tr("Anti-aliasing (3D)"), m, trList({"Off", "2x", "4x"}))) s.msaa = m == 2 ? 4 : m == 1 ? 2 : 1;
}
void anisoChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int a = s.aniso >= 16 ? 2 : s.aniso >= 4 ? 1 : 0;
    if (ui.choice(r, tr("Texture filtering (3D)"), a, trList({"Off", "4x", "16x"}))) s.aniso = a == 2 ? 16 : a == 1 ? 4 : 1;
}
// 3D resolution (Settings::resolution3d): Auto / 100 % / 75 % / 50 % of the view's pixels per axis.
void resolution3dChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    static constexpr int kValues[4] = {0, 100, 75, 50};
    int i = 0;
    for (int k = 0; k < 4; ++k)
        if (kValues[k] == s.resolution3d) i = k;
    if (ui.choice(r, tr("3D resolution"), i, trList({"Auto", "100%", "75%", "50%"}))) s.resolution3d = kValues[i];
}
void hdrOutputChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int h = s.hdrOutput ? 1 : 0;
    const char* label = s.hdrOutput != gHdrRequested ? "Restart to apply" : "HDR display";
    if (ui.choice(r, tr(label), h, trList({"Off", gHdrActive ? "On (active)" : "On"}))) s.hdrOutput = h == 1;
}
// Display: VSync On / Off / Adaptive and the frame limit.
void vsyncChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = static_cast<int>(s.vsync);
    if (ui.choice(r, tr("VSync"), v, trList({"On", "Off", "Adaptive"}))) s.vsync = static_cast<Settings::VSync>(v);
}
// Windows: Vulkan / Direct3D 12 for the next start (Settings::gpuDriver).
std::string gActiveGpuDriver;  // setActiveGpuDriver
void gpuDriverChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    static const char* const kValues[] = {"auto", "vulkan", "direct3d12"};
    int g = 0;
    for (int i = 0; i < 3; ++i)
        if (s.gpuDriver == kValues[i]) g = i;
    // Applied when the game starts: the label says so until the chosen one is running (Auto: whatever runs).
    const bool pending = g > 0 && gActiveGpuDriver != kValues[g];
    const std::string active = gActiveGpuDriver == "vulkan" ? "Vulkan" : gActiveGpuDriver == "direct3d12" ? "Direct3D 12" : "";
    const std::vector<std::string> labels = {active.empty() ? std::string(tr("Auto")) : std::string(tr("Auto")) + " (" + active + ")",
                                             "Vulkan", "Direct3D 12"};
    if (ui.choice(r, tr(pending ? "Restart to apply" : "Graphics API"), g, labels)) s.gpuDriver = kValues[g];
}
void fpsLimitChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    // -1 = Display refresh (default), 0 = Unlimited.
    static const int kValues[] = {-1, 30, 60, 120, 144, 240, 0};
    int f = 0;
    for (int i = 0; i < 7; ++i)
        if (kValues[i] == s.fpsLimit) f = i;
    if (ui.choice(r, tr("Frame rate limit"), f, trList({"Display refresh", "30", "60", "120", "144", "240", "Unlimited"}))) s.fpsLimit = kValues[f];
}

// Display adjustments (Settings::brightness / contrast / gamma / saturation; render/hdr.hpp
// DisplayAdjust): one full-width slider row each (half rows left the tracks too short), then
// "Reset picture" and a test pattern
// (grey steps from black to white, the near-black ones to set the black level, and colour patches).
// The pattern is drawn like the rest of the frame, so it shows the adjustments live (in game the
// battlefield behind the options shows them too). Enhanced / 3D only: Original draws the 1998
// picture untouched.
std::string signedText(int v) { return v > 0 ? "+" + std::to_string(v) : std::to_string(v); }
constexpr int kDisplayAdjustRows = 5;
void displayAdjustRows(Ui& ui, Settings& s, const std::function<SDL_FRect(int)>& row);
void classicViewChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    // Tab (touch: the "1998" button) shows the battlefield in the original 1998 graphics.
    int cv = static_cast<int>(s.classicView);
    if (ui.choice(r, tr(kTouchPlatform ? "Classic view (1998 button)" : "Classic view key (Tab)"), cv, trList({"Off", "Hold", "Toggle"})))
        s.classicView = static_cast<Settings::ClassicView>(cv);
}

// The touch layout (Auto / Phone / Tablet; docs/ios.md "Phone layout") and the phone UI size.
void touchLayoutChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int tl = static_cast<int>(s.touchLayout);
    if (ui.choice(r, tr("Touch UI"), tl, trList({"Auto", "Phone", "Tablet"}))) s.touchLayout = static_cast<Settings::TouchLayout>(tl);
}
void phoneUiSizeChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int z = static_cast<int>(s.phoneUiSize);
    if (ui.choice(r, tr("HUD size"), z, trList({"Tiny", "Small", "Normal"}))) s.phoneUiSize = static_cast<Settings::PhoneUiSize>(z);
}

// Left / right halves of a row (8 px apart).
SDL_FRect leftHalf(const SDL_FRect& r) { return {r.x, r.y, std::floor(r.w / 2) - 4, r.h}; }
SDL_FRect rightHalf(const SDL_FRect& r) {
    const float half = std::floor(r.w / 2);
    return {r.x + half + 4, r.y, r.w - half - 4, r.h};
}

// A row split 56 / 44 (a long left label next to a short right one: Tactical pause | Drag keeps selection).
SDL_FRect leftWide(const SDL_FRect& r) { return {r.x, r.y, std::floor(r.w * 0.56f) - 4, r.h}; }
SDL_FRect rightNarrow(const SDL_FRect& r) {
    const float l = std::floor(r.w * 0.56f);
    return {r.x + l + 4, r.y, r.w - l - 4, r.h};
}

// Not original when Navigate (Settings::minimapNav): the radar box without a working radar stays black with
// the camera rectangle and moves the camera; Original keeps the 1998 house logo that takes no clicks.
void minimapNavChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = int(s.minimapNav);
    if (ui.choice(r, tr("Minimap without radar"), v, trList({"Auto", "Original", "Navigate"}))) s.minimapNav = Settings::MinimapNav(v);
}

// Scroll wheel / trackpad (issue #9; render/scroll_input.hpp).
void scrollDeviceChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = static_cast<int>(s.scrollDevice);
    if (ui.choice(r, tr("Scroll wheel / trackpad"), v, trList({"Auto", "Trackpad", "Mouse"})))
        s.scrollDevice = static_cast<Settings::ScrollDevice>(v);
}

// Announcer (not original; game/sound_system.hpp): the 1998 speech queue or the Modern one.
void armyKeyChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int index = s.armyKey - 2;
    if (ui.choice(r, tr("Select army"), index, {"F2", "F3", "F4"})) s.armyKey = index + 2;
}

void announcerChoice(Ui& ui, Settings& s, const SDL_FRect& r) {
    int v = s.modernAnnouncer ? 1 : 0;
    if (ui.choice(leftHalf(r), tr("Announcer"), v, trList({"Original", "Modern"}))) s.modernAnnouncer = v == 1;
    int key = s.alarmKey - 'J';
    if (ui.choice(rightHalf(r), tr("Last alarm key"), key, {"J", "K", "L"})) s.alarmKey = char('J' + key);
}

// Limits (not original when Unlimited; re/notes/limits.md): order limit (64 units per group
// order, applies at once) and unit limit (1000 objects per side, used by the next new game).
void limitChoices(Ui& ui, Settings& s, const SDL_FRect& orders, const SDL_FRect& units) {
    int ol = s.unlimitedOrders ? 1 : 0;
    if (ui.choice(orders, tr("Order limit"), ol, trList({"Original", "Unlimited"}))) s.unlimitedOrders = ol == 1;
    int ul = s.unlimitedUnits ? 1 : 0;
    if (ui.choice(units, tr("Unit limit (new games)"), ul, trList({"Original", "Unlimited"}))) s.unlimitedUnits = ul == 1;
}

void displayAdjustRows(Ui& ui, Settings& s, const std::function<SDL_FRect(int)>& row) {
    ui.slider(row(0), tr("Brightness"), s.brightness, Settings::kMinDisplayAdjust, Settings::kMaxDisplayAdjust,
              signedText(s.brightness));
    ui.slider(row(1), tr("Contrast"), s.contrast, Settings::kMinDisplayAdjust, Settings::kMaxDisplayAdjust,
              signedText(s.contrast));
    char g[16];
    std::snprintf(g, sizeof g, "%.2f", double(s.gamma) / 100.0);
    ui.slider(row(2), tr("Gamma"), s.gamma, Settings::kMinGamma, Settings::kMaxGamma, g);
    ui.slider(row(3), tr("Saturation"), s.saturation, Settings::kMinDisplayAdjust, Settings::kMaxDisplayAdjust,
              signedText(s.saturation));
    const SDL_FRect r3 = row(4);
    const SDL_FRect lr = leftHalf(r3);
    const float bw = std::min(lr.w, std::max(lr.w * 0.6f, ui.textWidth(tr("Reset picture"), ui.textScale) + 20 * ui.textScale));
    if (ui.button(SDL_FRect{lr.x, r3.y, bw, r3.h}, tr("Reset picture"), ButtonStyle::Normal, s.displayAdjusted())) s.resetDisplayAdjust();
    const SDL_FRect pr{lr.x + bw + 8, r3.y + 2, r3.x + r3.w - (lr.x + bw + 8), r3.h - 4};
    if (!s.enhanced()) {
        const float ts = ui.textScale;
        ui.text(tr("Enhanced / 3D only"), pr.x + pr.w - 4, r3.y + (r3.h - ui.textHeight(ts)) / 2, theme::kDim, ts, Align::Right);
        return;
    }
    // Test pattern: 12 grey steps (sRGB codes; 0 / 8 / 16 / 28 should stay distinguishable from black),
    // then sand, red, green, blue.
    static const Uint8 kGrey[] = {0, 8, 16, 28, 44, 64, 92, 124, 160, 196, 228, 255};
    static const Colour kColours[] = {{214, 168, 104, 255}, {200, 40, 32, 255}, {48, 160, 60, 255}, {40, 72, 200, 255}};
    const int n = int(std::size(kGrey)) + int(std::size(kColours));
    const float cw = pr.w / float(n + 1);  // one step of gap before the colours
    for (int i = 0; i < int(std::size(kGrey)); ++i)
        ui.fill(SDL_FRect{std::floor(pr.x + i * cw), pr.y, std::ceil(cw), pr.h}, Colour{kGrey[i], kGrey[i], kGrey[i], 255});
    for (int i = 0; i < int(std::size(kColours)); ++i)
        ui.fill(SDL_FRect{std::floor(pr.x + (i + 1 + int(std::size(kGrey))) * cw), pr.y, std::ceil(cw) - 1, pr.h}, kColours[i]);
}

}  // namespace

int gameplayOptionRows(Ui& ui, Settings& s, const std::function<SDL_FRect(int)>& row) {
    // GameSpeed 0..100 like dune2000.ini; the label shows the resulting model tick rate.
    ui.slider(row(0), render::trf("Game speed (%d ticks/s)", s.ticksPerSecond()), s.gameSpeed, Settings::kMinGameSpeed,
              Settings::kMaxGameSpeed, std::to_string(s.gameSpeed));
    // ScrollRate 4..40 pixels per frame (default 20).
    ui.slider(row(1), tr("Scroll speed"), s.scrollRate, Settings::kMinScrollRate, Settings::kMaxScrollRate, std::to_string(s.scrollRate));
    // Mouse controls | attack-move (not original; game/attack_move.cpp).
    int controls = s.controls == Settings::Controls::Modern ? 1 : 0;
    if (ui.choice(leftHalf(row(2)), tr("Mouse controls"), controls, trList({"Original", "Modern"})))
        s.controls = controls == 1 ? Settings::Controls::Modern : Settings::Controls::Original;
    ui.toggle(rightHalf(row(2)), tr("Attack-move (A)"), s.attackMove);
    // Smooth motion (render-only interpolation) | the frame-time overlay (App::drawPerfOverlay).
    ui.toggle(leftHalf(row(3)), tr("Smooth unit motion"), s.smoothMotion);
    ui.toggle(rightHalf(row(3)), tr("Frame time"), s.perfOverlay);
    // Not original: counted / infinite unit queues (re/notes/economy.md §10).
    int pq = s.extendedQueue() ? 1 : 0;
    if (ui.choice(leftHalf(row(4)), tr("Production queue"), pq, trList({"Original", "Extended"})))
        s.productionQueue = pq == 1 ? Settings::ProductionQueue::Extended : Settings::ProductionQueue::Original;
    // Camera inertia / eased zoom (not original; platform/camera_smooth.hpp).
    ui.toggle(rightHalf(row(4)), tr("Smooth camera"), s.smoothCamera);
    // Cheats | factory rally points (not original; game/rally.cpp).
    ui.toggle(leftHalf(row(5)), tr("Cheats"), s.cheats);
    ui.toggle(rightHalf(row(5)), tr("Factory rally points"), s.rallyPoints);
    limitChoices(ui, s, row(6), row(7));
    // Not original: Modern movement (game/modern_move.cpp); a rule of the game, chosen when it starts.
    int mv = s.modernMovement ? 1 : 0;
    if (ui.choice(leftHalf(row(8)), tr("Unit movement (new games)"), mv, trList({"Original", "Modern"}))) s.modernMovement = mv == 1;
    ui.toggle(rightHalf(row(8)), tr("Veterancy (new games)"), s.veterancy);  // not original (game/veterancy.cpp)
    // Not original: the tactical pause (Space; platform/session.cpp), the minimap without radar.
    if (s.controls == Settings::Controls::Original) {  // (the right button only deselects with Original controls)
        ui.toggle(leftWide(row(9)), tr("Tactical pause (Space)"), s.tacticalPause);
        ui.toggle(rightNarrow(row(9)), tr("Drag keeps selection"), s.rightDragKeepsSelection);
    } else {
        ui.toggle(row(9), tr("Tactical pause (Space)"), s.tacticalPause);
    }
    minimapNavChoice(ui, s, row(10));
    scrollDeviceChoice(ui, s, row(11));
    announcerChoice(ui, s, row(12));
    armyKeyChoice(ui, s, rightHalf(row(13)));
    ui.toggle(leftHalf(row(13)), tr("Upgrade reminder"), s.upgradeReminder);  // not original: the UPGRADE button pulses
    return kGameplayOptionRows;
}

int inGameOptionRows(Ui& ui, Settings& s, const std::function<SDL_FRect(int)>& rowIn) {
    // Row 14 is the scroll device, 15 the announcer, 16 the upgrade reminder; the Enhanced rows below keep their numbers written as 14.. and are shifted here.
    const auto row = [&](int i) { return rowIn(i >= 14 ? i + 3 : i); };
    const Settings::PresetValues before = s.presetValues();
    resolutionOrScale(ui, s, row(0));
    ui.slider(row(1), render::trf("Game speed (%d ticks/s)", s.ticksPerSecond()), s.gameSpeed, Settings::kMinGameSpeed,
              Settings::kMaxGameSpeed, std::to_string(s.gameSpeed));
    ui.slider(row(2), tr("Scroll speed"), s.scrollRate, Settings::kMinScrollRate, Settings::kMaxScrollRate, std::to_string(s.scrollRate));
    int controls = s.controls == Settings::Controls::Modern ? 1 : 0;
    if (ui.choice(leftHalf(row(3)), tr("Mouse controls"), controls, trList({"Original", "Modern"})))
        s.controls = controls == 1 ? Settings::Controls::Modern : Settings::Controls::Original;
    ui.toggle(rightHalf(row(3)), tr("Attack-move (A)"), s.attackMove);
    ui.toggle(leftHalf(row(4)), tr("Smooth unit motion"), s.smoothMotion);
    ui.toggle(rightHalf(row(4)), tr("Frame time"), s.perfOverlay);
    int pq = s.extendedQueue() ? 1 : 0;
    if (ui.choice(leftHalf(row(5)), tr("Production queue"), pq, trList({"Original", "Extended"})))
        s.productionQueue = pq == 1 ? Settings::ProductionQueue::Extended : Settings::ProductionQueue::Original;
    ui.toggle(rightHalf(row(5)), tr("Smooth camera"), s.smoothCamera);
    ui.toggle(leftHalf(row(6)), tr("Cheats"), s.cheats);
    renderChoice(ui, s, rightHalf(row(6)));
    // Enhanced presentation (docs/enhanced-graphics.md): art | effects, health bars | shroud.
    artChoice(ui, s, leftHalf(row(7)));
    effectsChoice(ui, s, rightHalf(row(7)));
    healthChoice(ui, s, leftHalf(row(8)), "Health");
    shroudChoice(ui, s, rightHalf(row(8)));
    // Factory rally points; 3D, same row: the sun shadow map.
    if (s.threeD()) {
        ui.toggle(leftHalf(row(9)), tr("Factory rally points"), s.rallyPoints);
        ui.toggle(rightHalf(row(9)), tr("Sun shadows"), s.shadows3d);
    } else {
        ui.toggle(leftHalf(row(9)), tr("Factory rally points"), s.rallyPoints);
        shroudLookChoice(ui, s, rightHalf(row(9)));  // (3D: row 25)
    }
    limitChoices(ui, s, row(10), row(11));
    // Not original: the tactical pause (Space; platform/session.cpp).
    if (s.controls == Settings::Controls::Original) {
        ui.toggle(leftWide(row(12)), tr("Tactical pause (Space)"), s.tacticalPause);
        ui.toggle(rightNarrow(row(12)), tr("Drag keeps selection"), s.rightDragKeepsSelection);
    } else {
        ui.toggle(row(12), tr("Tactical pause (Space)"), s.tacticalPause);
    }
    minimapNavChoice(ui, s, row(13));
    scrollDeviceChoice(ui, s, rowIn(14));
    announcerChoice(ui, s, rowIn(15));
    armyKeyChoice(ui, s, rightHalf(rowIn(16)));
    ui.toggle(leftHalf(rowIn(16)), tr("Upgrade reminder"), s.upgradeReminder);
    int n = 17;  // rows 0..16 (the lambda above shifts the later ones)
    // Enhanced / 3D (not original): panel transparency | terrain (2D: Original tiles / Upscaled /
    // Designed / Faithful; 3D: the original tiles on the heightfield or the designed materials,
    // "Designed" (terrain v2) or "Faithful" (v3, laid out after the original tiles; short names:
    // the in-game row is half as wide), then the classic view key.
    if (s.enhanced()) {
        panelChoice(ui, s, leftHalf(row(14)));
        if (s.threeD()) terrain3dChoice(ui, s, rightHalf(row(14)));
        else terrain2dChoice(ui, s, rightHalf(row(14)));
        timeOfDayChoice(ui, s, leftHalf(row(15)));
        lightingChoice(ui, s, rightHalf(row(15)));
        if (s.threeD()) {
            classicViewChoice(ui, s, leftHalf(row(16)));
            ui.toggle(rightHalf(row(16)), tr("Reimagined (experimental)"), s.reimagined);
        } else {
            classicViewChoice(ui, s, row(16));
        }
        touchLayoutChoice(ui, s, leftHalf(row(17)));
        phoneUiSizeChoice(ui, s, rightHalf(row(17)));
        // Effects intensity | 3D: the Reimagined ground clutter (both apply live).
        if (s.threeD()) {
            effectsIntensityChoice(ui, s, leftHalf(row(18)));
            groundDetailChoice(ui, s, rightHalf(row(18)));
        } else {
            // Enhanced 2D: effects intensity | vehicle wrecks (docs/enhanced-graphics.md "Vehicle wrecks").
            effectsIntensityChoice(ui, s, leftHalf(row(18)));
            ui.toggle(rightHalf(row(18)), tr("Vehicle wrecks"), s.vehicleWrecks);
            // The wind: dust haze shadows | sand drift gusts (docs/enhanced-graphics.md "Dust haze and sand drift").
            ui.toggle(leftHalf(row(19)), tr("Dust haze"), s.dustHaze);
            ui.toggle(rightHalf(row(19)), tr("Sand drift"), s.sandDrift);
        }
        // 3D: the Reimagined atmosphere - dust haze | ground dust (docs/3d-mode.md "Dust haze", "Vehicle dust trails"),
        // then the aerial haze (docs/3d-mode.md "Aerial haze") | the world beyond the map ("World beyond the map").
        int r0 = 22;  // (2D: the wind row 19, the wildlife | infantry size row 20, the storm lightning row 21)
        if (s.threeD()) {
            dustRows(ui, s, leftHalf(row(19)), rightHalf(row(19)));
            ui.toggle(leftHalf(row(20)), tr("Aerial haze"), s.aerialHaze);
            surroundChoice(ui, s, rightHalf(row(20)));
            // docs/3d-mode.md "Realistic grade" | "Vehicle wrecks"
            ui.toggle(leftHalf(row(21)), tr("Realistic grade"), s.naturalGrade);
            ui.toggle(rightHalf(row(21)), tr("Vehicle wrecks"), s.vehicleWrecks);
            // docs/3d-mode.md "Photo terrain" | "Ambient occlusion"
            ui.toggle(leftHalf(row(22)), tr("Photo terrain"), s.photoTerrain);
            ui.toggle(rightHalf(row(22)), tr("Ambient occlusion"), s.ambientOcclusion);
            // docs/3d-mode.md "Sand drift" | "Wildlife" (render/wildlife.*)
            ui.toggle(leftHalf(row(23)), tr("Sand drift"), s.sandDrift);
            ui.toggle(rightHalf(row(23)), tr("Wildlife"), s.wildlife);
            infantrySizeChoice(ui, s, leftHalf(row(24)));  // Settings::infantryScale (render only)
            infantry3dChoice(ui, s, rightHalf(row(24)));   // Settings::infantry3d: models | original sprites
            shroudLookChoice(ui, s, leftHalf(row(25)));    // Settings::shroudLook (2D: row 9)
            // The Sandstorm shroud's lightning (docs/enhanced-graphics.md "Storm lightning"; 2D: row 21).
            ui.toggle(rightHalf(row(25)), tr("Storm lightning"), s.stormLightning);
            r0 = 26;
        } else {
            // Enhanced 2D: the wildlife (docs/enhanced-graphics.md "Wildlife"; render/wildlife.*) | infantry size.
            ui.toggle(leftHalf(row(20)), tr("Wildlife"), s.wildlife);
            infantrySizeChoice(ui, s, rightHalf(row(20)));  // Settings::infantryScale (render only)
            // The Sandstorm shroud's lightning (docs/enhanced-graphics.md "Storm lightning"; 3D: row 25).
            ui.toggle(leftHalf(row(21)), tr("Storm lightning"), s.stormLightning);
            r0 = 22;
        }
        // Display adjustments: the battlefield behind the options shows them live.
        displayAdjustRows(ui, s, [&](int i) { return row(r0 + i); });
        n = s.threeD() ? kInGameOptionRows : kInGameOptionRows - 4;  // (2D: storm lightning alone, no 3D-only rows)
    }
    s.noteGraphicsEdit(before);
    return n;
}

namespace {

// A group header of the Graphics page: the name, a note on the right (dim) and a rule below.
float header(Ui& ui, const OptionListLayout& L, float y, const char* label, const char* note = nullptr) {
    const SDL_FRect r = L.rect(y, L.headerH);
    const float ts = ui.textScale;
    const float ty = r.y + r.h - ui.textHeight(ts) - 3;
    ui.text(tr(label), r.x + 4, ty, theme::kAccent, ts);
    if (note) ui.text(tr(note), r.x + r.w - 4, ty, theme::kDim, ts, Align::Right);
    ui.fill(SDL_FRect{r.x, r.y + r.h - 1, r.w, 1}, Colour{150, 102, 52, 140});
    return L.headerH + L.gap;
}

}  // namespace

namespace {
int gRedesignOverride = -1;
}

void overrideRedesignArtPackInstalled(int v) { gRedesignOverride = v; }

bool redesignArtPackInstalled() {
    if (gRedesignOverride >= 0) return gRedesignOverride > 0;
    static bool any = false;
    static int gen = -1;
    if (gen != render::ArtPack::generation()) {
        gen = render::ArtPack::generation();
        any = false;
        // (the downloaded main pack counts even when its pack.ini names no kind)
        for (const std::string& p : render::ArtPack::available())
            any = any || render::ArtPack::isRedesign(p) || p.rfind("opend2k-redesign", 0) == 0;
    }
    return any;
}

void setActiveGpuDriver(const char* driver) { gActiveGpuDriver = driver ? driver : ""; }

float displayOptionList(Ui& ui, Settings& s, const OptionListLayout& L, float y0, SDL_Window* window) {
    float y = y0;
    resolutionOrScale(ui, s, L.rect(y, L.rowH));
    y += L.rowH + L.gap;
    const SDL_FRect r = L.rect(y, L.rowH);
    if (ui.toggle(leftHalf(r), tr("Fullscreen"), s.fullscreen) && window) SDL_SetWindowFullscreen(window, s.fullscreen);
    renderChoice(ui, s, rightHalf(r));
    y += L.rowH + L.gap;
    if constexpr (!kTouchPlatform) {  // (touch devices are always full screen at their own resolution)
        fullscreenScaleChoice(ui, s, L.rect(y, L.rowH));
        y += L.rowH + L.gap;
    }
    const SDL_FRect r2 = L.rect(y, L.rowH);
    touchLayoutChoice(ui, s, leftHalf(r2));
    phoneUiSizeChoice(ui, s, rightHalf(r2));
    y += L.rowH + L.gap;
    const SDL_FRect r3 = L.rect(y, L.rowH);
    vsyncChoice(ui, s, leftHalf(r3));
    fpsLimitChoice(ui, s, rightHalf(r3));
    y += L.rowH + L.gap;
    // HDR: rendering (Enhanced / 3D, Modern lighting) and the EDR / HDR display output, under every tab.
    const SDL_FRect r4 = L.rect(y, L.rowH);
    ui.toggle(leftHalf(r4), tr("HDR rendering"), s.hdr);
    hdrOutputChoice(ui, s, rightHalf(r4));
    y += L.rowH + L.gap;
    // Brightness, Contrast, Gamma, Saturation, Reset + test pattern (Enhanced / 3D).
    displayAdjustRows(ui, s, [&](int i) { return L.rect(y + float(i) * (L.rowH + L.gap), L.rowH); });
    y += kDisplayAdjustRows * (L.rowH + L.gap);
#if defined(_WIN32)
    gpuDriverChoice(ui, s, L.rect(y, L.rowH));
    y += L.rowH + L.gap;
#endif
    return y - y0;
}

float graphicsOptionList(Ui& ui, Settings& s, const OptionListLayout& L, float y0, SDL_Window* window, PictureProbe* probe) {
    const Settings::PresetValues before = s.presetValues();
    const char* enhancedOnly = s.enhanced() ? nullptr : "Enhanced / 3D only";
    float y = y0;
    PictureOption hovered = PictureOption::None, focused = PictureOption::None;
    int hoverDir = 1;
    // Wraps one widget: notes it when it is under the mouse / has the focus (the previews).
    auto pic = [&](PictureOption o, auto&& draw) {
        const int id0 = ui.widgetCount();
        draw();
        const int id1 = ui.widgetCount();
        if (ui.hoverId() >= id0 && ui.hoverId() < id1) hovered = o, hoverDir = ui.hoverDir();
        if (ui.focus() >= id0 && ui.focus() < id1) focused = o;
    };
    auto row = [&](auto&& draw) {
        draw(L.rect(y, L.rowH));
        y += L.rowH + L.gap;
    };
    y += header(ui, L, y, "Mode", Settings::modelPackInstalled() ? nullptr : Settings::kNeeds3dPackNote);
    row([&](const SDL_FRect& r) { pic(PictureOption::Mode, [&] { modeChoice(ui, s, r); }); });
    y += header(ui, L, y, "Terrain", enhancedOnly);
    row([&](const SDL_FRect& r) { pic(PictureOption::Terrain2D, [&] { terrain2dChoice(ui, s, r); }); });
    if (L.getArtPack && !redesignArtPackInstalled()) {
        // No redesign pack: "Original" here means the 1998 sprites - offer the download.
        const SDL_FRect hr = L.rect(y, L.headerH);
        header(ui, L, y, "Art", nullptr);
        const float bw = std::min(hr.w * 0.5f, ui.textWidth(tr("Get the art pack"), ui.textScale * 0.85f) + 16 * ui.textScale);
        if (ui.button(SDL_FRect{hr.x + hr.w - bw, hr.y + 1, bw, hr.h - 3}, tr("Get the art pack"), ButtonStyle::Primary, true, 0.85f))
            L.getArtPack();
        y += L.headerH + L.gap;
    } else {
        y += header(ui, L, y, "Art", enhancedOnly);
    }
    row([&](const SDL_FRect& r) { pic(PictureOption::Art, [&] { artChoice(ui, s, r); }); });
    y += header(ui, L, y, "Effects", enhancedOnly);
    row([&](const SDL_FRect& r) {
        pic(PictureOption::Effects, [&] { effectsChoice(ui, s, leftHalf(r)); });
        effectsIntensityChoice(ui, s, rightHalf(r));
    });
    row([&](const SDL_FRect& r) {
        vehicleAnimationChoice(ui, s, leftHalf(r));
        // Vehicles drive round corners, turrets slew (render/smooth_drive.hpp; not part of the preset match).
        ui.toggle(rightHalf(r), tr("Smooth driving"), s.smoothDriving);
    });
    // Vehicle wrecks (with Modern effects): a destroyed vehicle stays a few seconds as a charred hulk - Enhanced 2D its
    // darkened sprite (docs/enhanced-graphics.md "Vehicle wrecks"), Reimagined 3D its burning model (docs/3d-mode.md
    // "Vehicle wrecks"). Off = it vanishes in its explosion.
    // | Wildlife (Enhanced 2D and 3D; docs/enhanced-graphics.md "Wildlife"): a few small desert animals - mice, hawks,
    // bats at night, scorpions - render only, never on shrouded cells.
    row([&](const SDL_FRect& r) {
        ui.toggle(leftHalf(r), tr("Vehicle wrecks"), s.vehicleWrecks);
        ui.toggle(rightHalf(r), tr("Wildlife"), s.wildlife);
    });
    // The wind (Enhanced 2D and Reimagined 3D, one switch each): the dust haze - soft shadows of high dust veils
    // drifting over the map (docs/enhanced-graphics.md "Dust haze and sand drift", docs/3d-mode.md "Dust haze") |
    // the sand drift - rare gusts of sand skimming the open sand (docs/3d-mode.md "Sand drift").
    row([&](const SDL_FRect& r) {
        ui.toggle(leftHalf(r), tr("Dust haze"), s.dustHaze);
        ui.toggle(rightHalf(r), tr("Sand drift"), s.sandDrift);
    });
    y += header(ui, L, y, "Lighting", enhancedOnly);
    row([&](const SDL_FRect& r) {
        pic(PictureOption::TimeOfDay, [&] { timeOfDayChoice(ui, s, leftHalf(r)); });
        pic(PictureOption::Lighting, [&] { lightingChoice(ui, s, rightHalf(r)); });
    });
    // (The Headlights Warm | Natural row is hidden in 0.0.4: Natural is buggy, back in 0.0.5; docs/ROADMAP.md.)
    y += header(ui, L, y, "Quality", enhancedOnly);
    // (HDR rendering / HDR display moved to Display, under every tab: owner 2026-11-13)
    row([&](const SDL_FRect& r) {
        pic(PictureOption::Quality, [&] { qualityChoice(ui, s, leftHalf(r)); });
        pic(PictureOption::Msaa, [&] { msaaChoice(ui, s, rightHalf(r)); });
    });
    row([&](const SDL_FRect& r) {
        pic(PictureOption::Aniso, [&] { anisoChoice(ui, s, leftHalf(r)); });
        resolution3dChoice(ui, s, rightHalf(r));
    });
    y += header(ui, L, y, "Shroud", enhancedOnly);
    // The edge | what covers the unexplored ground (black / a drifting sandstorm haze).
    row([&](const SDL_FRect& r) {
        pic(PictureOption::Shroud, [&] { shroudChoice(ui, s, leftHalf(r)); });
        shroudLookChoice(ui, s, rightHalf(r));
    });
    // The Sandstorm look's lightning: rare soft flashes deep inside the storm (off: none at all).
    row([&](const SDL_FRect& r) { ui.toggle(r, tr("Storm lightning"), s.stormLightning); });
    y += header(ui, L, y, "Interface", enhancedOnly);
    row([&](const SDL_FRect& r) { pic(PictureOption::Panel, [&] { panelChoice(ui, s, r); }); });
    row([&](const SDL_FRect& r) { pic(PictureOption::HealthBars, [&] { healthChoice(ui, s, r, "Health bars"); }); });
    row([&](const SDL_FRect& r) { groupNumbersChoice(ui, s, r); });
    row([&](const SDL_FRect& r) { infantrySizeChoice(ui, s, r); });
    y += header(ui, L, y, "3D", !Settings::modelPackInstalled() ? Settings::kNeeds3dPackNote : s.threeD() ? nullptr : "3D only");
    row([&](const SDL_FRect& r) { pic(PictureOption::Terrain3D, [&] { terrain3dChoice(ui, s, r); }); });
    row([&](const SDL_FRect& r) {
        pic(PictureOption::Shadows, [&] { ui.toggle(leftHalf(r), tr("Sun shadows"), s.shadows3d); });
        pic(PictureOption::Models3D, [&] { models3dChoice(ui, s, rightHalf(r)); });
    });
    // The PS1 disc's models were made for one fixed camera (open backs): with them the 3D camera keeps its
    // default yaw (Renderer3D::constrainPose; tilt and zoom still work) - say why under the row.
    if (s.models3d == Settings::Models3D::Ps1) {
        const float h = L.rowH * 0.8f;  // (page units, as the rows)
        const SDL_FRect r = L.rect(y, h);
        ui.text(tr(kPs1FixedCameraNote), r.x + r.w - 4, r.y + (r.h - ui.textHeight(ui.textScale)) / 2, theme::kDim, ui.textScale,
                Align::Right);
        y += h + L.gap;
    }
    // The infantry: the models or the original sprites standing in the 3D scene (GitHub issue #6).
    row([&](const SDL_FRect& r) { infantry3dChoice(ui, s, r); });
    // The "Reimagined" look (docs/3d-mode.md "Reimagined"): the 3D preset has it, 3D Classic not (part of their match).
    row([&](const SDL_FRect& r) { ui.toggle(r, tr("Reimagined look (experimental)"), s.reimagined); });
    // Its ground clutter (docs/3d-mode.md "Ground clutter"; render3d/ground_clutter.*).
    row([&](const SDL_FRect& r) { groundDetailChoice(ui, s, r); });
    // Its atmosphere: dust behind vehicles and round new buildings | its aerial perspective: the far part of a tilted
    // view fades into a warm desert haze (+ a gentle bloom). (Dust haze and Sand drift: under Effects, 2D and 3D.)
    row([&](const SDL_FRect& r) {
        ui.toggle(leftHalf(r), tr("Ground dust"), s.groundDust);
        ui.toggle(rightHalf(r), tr("Aerial haze"), s.aerialHaze);
    });
    // Its world beyond the map: a decorative desert around the battlefield instead of the void, and a little
    // camera travel past the edges (docs/3d-mode.md "World beyond the map"; render3d/surround.*).
    row([&](const SDL_FRect& r) { surroundChoice(ui, s, r); });
    // Its natural colour grade (docs/3d-mode.md "Realistic grade"): calmer ground, rust spice, darker dusty models,
    // a filmic grade, ground occlusion. Off = the vivid look.
    row([&](const SDL_FRect& r) { ui.toggle(r, tr("Realistic grade"), s.naturalGrade); });
    // Its photographed ground (docs/3d-mode.md "Photo terrain": the CC0 scans of the photo terrain pack instead of
    // the procedural detail; without the pack the procedural ground stays) | its screen-space ambient occlusion
    // (docs/3d-mode.md "Ambient occlusion": soft creases where things meet, on the sky light only).
    row([&](const SDL_FRect& r) {
        ui.toggle(leftHalf(r), tr("Photo terrain"), s.photoTerrain);
        ui.toggle(rightHalf(r), tr("Ambient occlusion"), s.ambientOcclusion);
    });
    // How placed building models appear (render/building_dropin.hpp, render/building_assemble.hpp; not part of the preset match).
    row([&](const SDL_FRect& r) {
        int bp = static_cast<int>(s.buildingPlacement);
        if (ui.choice(r, tr("Building placement"), bp, trList({"Rise from rock", "Drop-in", "Assemble"})))
            s.buildingPlacement = static_cast<Settings::BuildingPlacement>(bp);
    });
    y += header(ui, L, y, "Display", "Not part of a preset");
    y += displayOptionList(ui, s, L, y, window);
    y += header(ui, L, y, "Classic view", enhancedOnly);
    row([&](const SDL_FRect& r) { classicViewChoice(ui, s, r); });
    if (probe) *probe = hovered != PictureOption::None ? PictureProbe{hovered, hoverDir} : PictureProbe{focused, 1};
    s.noteGraphicsEdit(before);
    return y - y0;
}

bool stepPictureOption(Settings& s, PictureOption o, int dir) {
    auto cyc = [dir](int v, int n) { return ((v + dir) % n + n) % n; };
    using P = PictureOption;
    switch (o) {
    case P::Mode: s.graphics = static_cast<Settings::Graphics>(cyc(static_cast<int>(s.graphics), 3)); return true;
    case P::Terrain2D: s.terrain2d = static_cast<Settings::Terrain2D>(cyc(static_cast<int>(s.terrain2d), 4)); return true;
    case P::Art: {
        static const std::vector<std::string> packs = render::ArtPack::available();  // as artChoice
        std::vector<std::string> values = {"original", "upscaled"};
        for (const auto& p : packs) values.push_back(p);
        int i = 1;
        for (std::size_t k = 0; k < values.size(); ++k)
            if (values[k] == s.artPack) i = int(k);
        s.artPack = values[std::size_t(cyc(i, int(values.size())))];
        return true;
    }
    case P::Effects: s.effects = s.effects == Settings::Effects::Modern ? Settings::Effects::Classic : Settings::Effects::Modern; return true;
    case P::TimeOfDay: s.timeOfDay = static_cast<Settings::TimeOfDay>(cyc(static_cast<int>(s.timeOfDay), 5)); return true;
    case P::Lighting: s.lighting = s.lighting == Settings::Lighting::Modern ? Settings::Lighting::Classic : Settings::Lighting::Modern; return true;
    case P::Quality: {
        const int q = static_cast<int>(s.quality());
        int n = cyc(q, 4);
        if (n == 3) n = cyc(n, 4);  // "Custom" is not a step
        s.applyQuality(static_cast<Settings::Quality>(n));
        return true;
    }
    case P::Hdr: s.hdr = !s.hdr; return true;
    case P::Msaa: {
        const int m = cyc(s.msaa >= 4 ? 2 : s.msaa >= 2 ? 1 : 0, 3);
        s.msaa = m == 2 ? 4 : m == 1 ? 2 : 1;
        return true;
    }
    case P::Aniso: {
        const int a = cyc(s.aniso >= 16 ? 2 : s.aniso >= 4 ? 1 : 0, 3);
        s.aniso = a == 2 ? 16 : a == 1 ? 4 : 1;
        return true;
    }
    case P::Shroud: s.shroud = s.shroud == Settings::Shroud::Soft ? Settings::Shroud::Classic : Settings::Shroud::Soft; return true;
    case P::Panel: s.panelTransparency = static_cast<Settings::PanelTransparency>(cyc(static_cast<int>(s.panelTransparency), 3)); return true;
    case P::HealthBars: s.healthBars = static_cast<Settings::HealthBars>(cyc(static_cast<int>(s.healthBars), 3)); return true;
    case P::Terrain3D: s.terrain3d = static_cast<Settings::Terrain3D>(cyc(static_cast<int>(s.terrain3d), 3)); return true;
    case P::Shadows: s.shadows3d = !s.shadows3d; return true;
    case P::Models3D: s.models3d = static_cast<Settings::Models3D>(cyc(static_cast<int>(s.models3d), 2)); return true;  // New, PS1
    case P::None: break;
    }
    return false;
}

void setPictureOption(Settings& dst, const Settings& src, PictureOption o) {
    using P = PictureOption;
    switch (o) {
    case P::Mode: dst.graphics = src.graphics; break;
    case P::Terrain2D: dst.terrain2d = src.terrain2d; break;
    case P::Art: dst.artPack = src.artPack; break;
    case P::Effects: dst.effects = src.effects; break;
    case P::TimeOfDay: dst.timeOfDay = src.timeOfDay; break;
    case P::Lighting: dst.lighting = src.lighting; break;
    case P::Quality:
        dst.hdr = src.hdr;
        dst.msaa = src.msaa;
        dst.aniso = src.aniso;
        break;
    case P::Hdr: dst.hdr = src.hdr; break;
    case P::Msaa: dst.msaa = src.msaa; break;
    case P::Aniso: dst.aniso = src.aniso; break;
    case P::Shroud: dst.shroud = src.shroud; break;
    case P::Panel: dst.panelTransparency = src.panelTransparency; break;
    case P::HealthBars: dst.healthBars = src.healthBars; break;
    case P::Terrain3D: dst.terrain3d = src.terrain3d; break;
    case P::Shadows: dst.shadows3d = src.shadows3d; break;
    case P::Models3D: dst.models3d = src.models3d; break;
    case P::None: break;
    }
}

const char* pictureOptionLabel(PictureOption o) {
    static const char* const kLabels[] = {"",         "Graphics mode", "Terrain",       "Art",
                                          "Effects",  "Time of day",   "Lighting",      "Quality",
                                          "HDR rendering", "Anti-aliasing (3D)", "Texture filtering (3D)", "Shroud",
                                          "Panel transparency", "Health bars", "3D terrain", "Sun shadows", "3D models"};
    return kLabels[static_cast<int>(o)];
}

std::string pictureOptionValue(const Settings& s, PictureOption o) {
    using P = PictureOption;
    auto pick = [](int i, std::initializer_list<const char*> names) {
        const int n = int(names.size());
        return std::string(tr(names.begin()[std::clamp(i, 0, n - 1)]));
    };
    switch (o) {
    case P::Mode: return pick(static_cast<int>(s.graphics), {"Original", "Enhanced", "3D"});
    case P::Terrain2D: return pick(static_cast<int>(s.terrain2d), {"Original tiles", "Upscaled", "Designed", "Faithful"});
    case P::Art: return s.artPack == "original" ? tr("Original") : s.artPack == "upscaled" || s.artPack.empty() ? tr("Upscaled") : s.artPack;
    case P::Effects: return pick(static_cast<int>(s.effects), {"Classic", "Modern"});
    case P::TimeOfDay: return pick(static_cast<int>(s.timeOfDay), {"Day", "Dawn", "Dusk", "Night", "Cycle"});
    case P::Lighting: return pick(static_cast<int>(s.lighting), {"Classic", "Modern"});
    case P::Quality: return pick(static_cast<int>(s.quality()), {"Low", "Medium", "High", "Custom"});
    case P::Hdr: return pick(s.hdr ? 1 : 0, {"Off", "On"});
    case P::Msaa: return pick(s.msaa >= 4 ? 2 : s.msaa >= 2 ? 1 : 0, {"Off", "2x", "4x"});
    case P::Aniso: return pick(s.aniso >= 16 ? 2 : s.aniso >= 4 ? 1 : 0, {"Off", "4x", "16x"});
    case P::Shroud: return pick(static_cast<int>(s.shroud), {"Classic", "Soft"});
    case P::Panel: return pick(static_cast<int>(s.panelTransparency), {"Off", "Light", "Medium"});
    case P::HealthBars: return pick(static_cast<int>(s.healthBars), {"Selected", "Damaged", "Always"});
    case P::Terrain3D: return pick(static_cast<int>(s.terrain3d), {"Original tiles", "Designed", "Faithful"});
    case P::Shadows: return pick(s.shadows3d ? 1 : 0, {"Off", "On"});
    case P::Models3D: return pick(static_cast<int>(s.models3d), {"New (art pack)", "PS1"});
    case P::None: break;
    }
    return {};
}

int languageOptionRows(Ui& ui, Settings& s, const std::function<SDL_FRect(int)>& row) {
    namespace lang = formats::lang;
    const int cp = lang::activeCodepage();
    const lang::Sources& src = languageSources();
    // Offered: every language with at least one part available, plus the current pick.
    std::vector<lang::Id> ids;
    std::vector<std::string> labels;
    for (lang::Id id : lang::kAll) {
        if (!lang::availability(id, src).any() && s.language != lang::code(id)) continue;
        ids.push_back(id);
        labels.push_back(lang::displayName(id, cp, true));  // brief: the long Russian (AI) name doesn't fit the row
    }
    int cur = 0;
    for (std::size_t i = 0; i < ids.size(); ++i)
        if (s.language == lang::code(ids[i])) cur = int(i);
    if (!ids.empty() && ui.choice(row(0), tr("Language"), cur, labels)) {
        s.language = lang::code(ids[std::size_t(cur)]);
        s.languageText = s.languageVoices = s.languageMovies = "";  // one pick switches everything
    }
    // Advanced: each part from any language ("Same" = the language above).
    static const char* const kShort[lang::kCount] = {"EN", "FR", "DE", "ES", "RU PS1", "RU PC", "RU AI", "PL"};
    auto part = [&](const SDL_FRect& r, const char* label, std::string& value, bool lang::Availability::*has) {
        std::vector<std::string> opts = {tr("Same")};
        std::vector<std::string> codes = {""};
        for (lang::Id id : lang::kAll) {
            if (!(lang::availability(id, src).*has) && value != lang::code(id)) continue;
            opts.push_back(kShort[static_cast<int>(id)]);
            codes.push_back(lang::code(id));
        }
        int i = 0;
        for (std::size_t k = 0; k < codes.size(); ++k)
            if (codes[k] == value) i = int(k);
        if (ui.choice(r, tr(label), i, opts)) value = codes[std::size_t(i)];
    };
    const SDL_FRect r1 = row(1), r2 = row(2);
    const float half = std::floor(r1.w / 2);
    part(SDL_FRect{r1.x, r1.y, half - 4, r1.h}, "Text", s.languageText, &lang::Availability::text);
    part(SDL_FRect{r1.x + half + 4, r1.y, r1.w - half - 4, r1.h}, "Voices", s.languageVoices, &lang::Availability::voices);
    part(SDL_FRect{r2.x, r2.y, half - 4, r2.h}, "Cutscenes", s.languageMovies, &lang::Availability::movies);
    // What the chosen language lacks (falls back to English), e.g. "needs the Russian PS1 disc image".
    if (const auto id = lang::fromCode(s.language)) {
        const lang::Availability a = lang::availability(*id, src);
        const std::string hint = a.needs.empty() ? std::string(tr("Advanced: mix text, voices, cutscenes")) : std::string(tr(a.needs));
        const float ts = ui.textScale;
        ui.text(ui.ellipsize(hint, r2.w - half - 16 * ts, ts), r2.x + half + 10 * ts, r2.y + (r2.h - ui.textHeight(ts)) / 2,
                a.needs.empty() ? theme::kDim : theme::kBad, ts);
    }
    // Russian text: the Fargus translation alone, with our fixes, or OpenD2K's own text (Settings::russianText;
    // docs/languages.md, docs/russian-translation-review.md). Shown only when the text language is Russian (owner
    // request). Without a Fargus folder the text is OpenD2K's whatever is chosen (formats resolve()).
    const std::string textLang = s.languageText.empty() ? s.language : s.languageText;
    const auto textId = lang::fromCode(textLang);
    const bool russianText = textId && lang::isRussian(*textId);
    if (russianText && lang::availability(lang::Id::RussianPc, src).text) {
        const lang::RuText cur = lang::ruTextFromCode(s.russianText).value_or(lang::RuText::Fixes);
        int fx = cur == lang::RuText::Fargus ? 0 : cur == lang::RuText::Fixes ? 1 : 2;
        const bool fargus = !src.translation.textDir.empty();
        const bool have = !src.ruFixesDir.empty();
        if (ui.choice(row(3), tr("Russian text"), fx,
                      trList({fargus ? "Fargus" : "Fargus (not found)",
                              !fargus ? "Fargus + fixes (not found)" : have ? "Fargus + fixes" : "Fargus + fixes (not found)",
                              src.ruOwnText.empty() ? "OpenD2K (not found)" : "OpenD2K"})))
            s.russianText = lang::ruTextCode(fx == 0 ? lang::RuText::Fargus : fx == 1 ? lang::RuText::Fixes : lang::RuText::OpenD2K);
    }
    return kLanguageOptionRows;
}

}  // namespace d2k::platform
