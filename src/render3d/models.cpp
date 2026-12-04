#include "render3d/models.hpp"
#include "formats/io.hpp"
#include "render/side_colour.hpp"
#include "formats/utf8_bom.hpp"

#include "render3d/model_assembly.hpp"

#include "formats/ps1_disc.hpp"
#include "formats/ps1_models.hpp"
#include "game/world.hpp"
#include "render/art_pack.hpp"
#include "render/buildup_fx.hpp"
#include "render/death_hand_flight.hpp"
#include "render/effects.hpp"
#include "render/mem_stats.hpp"
#include "render/scene_lights.hpp"
#include "render/smooth_drive.hpp"
#include "render/soft_shroud.hpp"
#include "render/vehicle_motion.hpp"
#include "render3d/cargo_hang.hpp"
#include "render3d/flight.hpp"
#include "render3d/gpu.hpp"
#include "render3d/model_anim.hpp"
#include "render3d/model_gltf.hpp"
#include "render3d/shader_blobs.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <atomic>
#include <map>
#include <set>
#include <thread>
#include <unordered_set>

namespace d2k::render3d {

namespace fs = std::filesystem;

namespace {

// pos3 nrm3 uv2 rgba4 params4 pbr2 + joints (4 bytes) + weights (4 bytes) in the next two floats
// + the Assemble part (render3d/model_assembly.hpp): pivot xyz + param (4 floats) and 4 bytes (t0, dur,
// motion, direction; all 0 = not a part).
constexpr int kVertexFloats = 25;
constexpr float kTwoPi = 6.28318530717959f;
constexpr float kPoseFps = 24.0f;  // pose / frame-map times: frames at 24 fps (as Blender exports them)

// model_vs / model_shadow_vs (one block layout for both, as the HLSL twin's cbuffer).
struct ModelVU {
    float viewProj[16];
    float model[16];
    float sun[4] = {};    // model_shadow_vs: towards the sun
    float plane[4] = {};  // model_shadow_vs: ground plane
    float skin[4] = {-1, 0, 0, 0};  // x = first palette entry, < 0 = not skinned
    float drive[4] = {};            // running gear (render3d/model_drive.hpp): 1 = on, odometer px, spin radians
};
using ShadowVU = ModelVU;

// The model vertex layout (both pipelines + the shadow depth pipeline).
struct VertexLayout {
    SDL_GPUVertexBufferDescription vbd{0, kVertexFloats * 4, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    SDL_GPUVertexAttribute at[10] = {{0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0},
                                    {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 12},
                                    {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 24},
                                    {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 32},
                                    {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 48},
                                    {5, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 64},
                                    {6, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, 72},
                                    {7, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, 76},
                                    {8, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 80},
                                    {9, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, 96}};
    SDL_GPUVertexInputState state() const { return {&vbd, 1, at, 10}; }
};
struct ModelFU {
    float house[4];
    float sunDir[4];
    float light[4];
    float fogColor[4];
    float fog[4];
    float map[4];
    float lightVP[16];
    float shadow[4];
    float walk[4];      // walkable cells: x0, z0 of the footprint's top-left cell, cell mask, min height
    float walkMode[4];  // x: 0 everything, 1 all but the walkable cells' parts, 2 only them
    float gplane[4];    // the model's ground plane (Realistic grade: the sand dust over its foot)
    float dust[4];      // x = 1 / the foot band's height (px; 0 = none), y = the dust's share
};

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

std::string underscored(std::string s) {
    for (char& c : s)
        if (c == ' ') c = '_';
    return s;
}

// models.ini: [NAME] scale= yaw= y= fit=contain|centre|off x= z= glow=blink anchor.fx_NAME= x y z [size [turret]]
// (docs/3d-models.md "models.ini").
std::map<std::string, GltfAdjust> readAdjust(const fs::path& file) {
    std::map<std::string, GltfAdjust> out;
    std::ifstream in(file);
    formats::skipUtf8Bom(in);
    std::string line, section;
    while (std::getline(in, line)) {
        if (const auto c = line.find_first_of(";#"); c != std::string::npos) line.erase(c);  // comments
        line = trim(line);
        if (line.empty()) continue;
        if (line[0] == '[') {
            section = trim(line.substr(1, line.find(']') - 1));
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos || section.empty()) continue;
        const std::string k = trim(line.substr(0, eq));
        const std::string val = trim(line.substr(eq + 1));
        const float v = std::strtof(val.c_str(), nullptr);
        GltfAdjust& a = out[section];
        if (k == "scale") a.scale = v;
        else if (k == "yaw") a.yawDeg = v;
        else if (k == "y") a.y = v;
        else if (k == "x") a.x = v;
        else if (k == "z") a.z = v;
        else if (k == "shrink") a.shrink = v != 0;
        else if (k == "glow") a.glowBlink = val == "blink" ? 1 : val == "pulse" ? 2 : 0;
        else if (k == "fit") {
            a.fit = val == "off" || val == "none" ? GltfAdjust::Fit::Off
                    : val == "centre" || val == "center" ? GltfAdjust::Fit::Centre
                                                         : GltfAdjust::Fit::Contain;
        } else if (k.rfind("anchor.", 0) == 0 && k.size() > 7) {
            GltfAdjust::Anchor an;
            an.name = k.substr(7);
            for (char& c : an.name) c = char(std::tolower(static_cast<unsigned char>(c)));
            char flag[16] = {};
            const int n = std::sscanf(val.c_str(), "%f %f %f %f %15s", &an.pos[0], &an.pos[1], &an.pos[2], &an.size, flag);
            an.onTurret = n >= 5 && std::string_view(flag) == "turret";
            if (n >= 3) a.anchors.push_back(an);
            else SDL_Log("3D models: models.ini [%s] %s: wants x y z [size [turret]]", section.c_str(), k.c_str());
        }
    }
    return out;
}

// Ground plan of a model (x / z bounds of its body, turret and house parts), world px.
bool planBounds(const formats::Model3D& m, float& x0, float& z0, float& x1, float& z1) {
    x0 = z0 = 1e30f;
    x1 = z1 = -1e30f;
    for (const auto* part : {&m.body, &m.turret, &m.house})
        for (std::size_t i = 0; i < part->corners(); ++i) {
            const float* v = part->pos(i);
            x0 = std::min(x0, v[0]);
            x1 = std::max(x1, v[0]);
            z0 = std::min(z0, v[2]);
            z1 = std::max(z1, v[2]);
        }
    return x1 >= x0;
}

// The centre of a building's occupied cells (tilesOccupiedAll): the glTF building models' origin,
// in px from the template's top-left; and the occupied cells' bounding box.
void footprintOrigin(const formats::BuildingTemplate& t, float& ox, float& oz, int& cx0, int& cy0, int& cx1, int& cy1) {
    const int fw = std::max(1, int(t.artWidth) / 32), fh = std::max(1, int(t.artHeight) / 32);
    int n = 0, sx = 0, sy = 0;
    cx0 = cy0 = 4;
    cx1 = cy1 = -1;
    for (int k = 0; k < 16; ++k)
        if (t.tilesOccupiedAll & (1u << k)) {
            ++n, sx += k % 4, sy += k / 4;
            cx0 = std::min(cx0, k % 4);
            cy0 = std::min(cy0, k / 4);
            cx1 = std::max(cx1, k % 4);
            cy1 = std::max(cy1, k / 4);
        }
    if (!n) {
        cx0 = cy0 = 0;
        cx1 = fw - 1;
        cy1 = fh - 1;
    }
    ox = n ? (float(sx) / float(n) + 0.5f) * 32 : float(fw) * 16;
    oz = n ? (float(sy) / float(n) + 0.5f) * 32 : float(fh) * 16;
}

// Moves a building model so that it stands on its template's occupied cells (docs/3d-models.md
// "Placement"): the redesigned models are authored so that their 45-degree 2D render lands on the
// original sprite, which can put parts of them outside the footprint in 3D (the refinery's drums
// stand ~0.4 tiles north of its cells). Contain / Centre also scale a model down that would still
// reach past the cells' box or into one of its unoccupied cells (GltfAdjust::shrink), so adjacent
// buildings never intersect. Returns the shift (px, of the plan centre) and the scale.
void fitToFootprint(formats::Model3D& m, const formats::BuildingTemplate& t, const GltfAdjust& a, float& dx, float& dz,
                    float& scale) {
    dx = a.x * 32;
    dz = a.z * 32;
    scale = 1;
    float cx = 0, cz = 0;  // the scale's centre (plan centre)
    float x0, z0, x1, z1;
    if (a.fit != GltfAdjust::Fit::Off && planBounds(m, x0, z0, x1, z1)) {
        float ox, oz;
        int cx0, cy0, cx1, cy1;
        footprintOrigin(t, ox, oz, cx0, cy0, cx1, cy1);
        // The cells' box relative to the origin.
        const float f[4] = {float(cx0 * 32) - ox, float((cx1 + 1) * 32) - ox, float(cy0 * 32) - oz, float((cy1 + 1) * 32) - oz};
        constexpr float kSlack = 0.5f;  // px: overhangs below half a pixel stay
        auto axis = [&](float lo, float hi, float f0, float f1) {
            if (a.fit == GltfAdjust::Fit::Centre || hi - lo > f1 - f0) return 0.5f * (f0 + f1) - 0.5f * (lo + hi);
            if (lo < f0 - kSlack) return f0 - lo;
            if (hi > f1 + kSlack) return f1 - hi;
            return 0.0f;
        };
        cx = 0.5f * (x0 + x1);
        cz = 0.5f * (z0 + z1);
        if (a.shrink) {
            // Parts more than kLow px above the ground must stay out of the unoccupied cells of the
            // box (deeper than kTol: they may touch the edge), and nothing may stick out of the box
            // by more than kTol. The largest scale (steps of 0.5 %) that achieves both.
            constexpr float kTol = 1.0f, kLow = 2.0f;
            std::uint32_t freeMask = 0;
            for (int y = cy0; y <= cy1; ++y)
                for (int x = cx0; x <= cx1; ++x)
                    if (!(t.tilesOccupiedAll & (1u << (y * 4 + x)))) freeMask |= 1u << (y * 4 + x);
            std::vector<float> tall;  // x, y, z of the parts that must keep out of free cells
            if (freeMask)
                for (const auto* part : {&m.body, &m.turret, &m.house})
                    for (const auto& v : part->tris)
                        if (v.pos[1] > kLow) tall.insert(tall.end(), {v.pos[0], v.pos[1], v.pos[2]});
            auto fits = [&](float s) {
                const float lx = cx + s * (x0 - cx), hx = cx + s * (x1 - cx), lz = cz + s * (z0 - cz), hz = cz + s * (z1 - cz);
                if (hx - lx > f[1] - f[0] + 2 * kTol || hz - lz > f[3] - f[2] + 2 * kTol) return false;
                const float sx = axis(lx, hx, f[0], f[1]), sz = axis(lz, hz, f[2], f[3]);
                for (std::size_t i = 0; i + 2 < tall.size(); i += 3) {
                    if (tall[i + 1] * s <= kLow) continue;
                    const float px = cx + s * (tall[i] - cx) + sx + ox, pz = cz + s * (tall[i + 2] - cz) + sz + oz;  // art box px
                    const int gx = int(std::floor(px / 32)), gz = int(std::floor(pz / 32));
                    if (gx < 0 || gz < 0 || gx > 3 || gz > 3 || !(freeMask & (1u << (gz * 4 + gx)))) continue;
                    const float ix = px - float(gx * 32), iz = pz - float(gz * 32);
                    if (std::min({ix, 32 - ix, iz, 32 - iz}) > kTol) return false;
                }
                return true;
            };
            while (scale > 0.6f && !fits(scale)) scale -= 0.005f;
            scale = std::max(scale, 0.6f);
        }
        dx += axis(cx + scale * (x0 - cx), cx + scale * (x1 - cx), f[0], f[1]);
        dz += axis(cz + scale * (z0 - cz), cz + scale * (z1 - cz), f[2], f[3]);
    }
    if (dx == 0 && dz == 0 && scale == 1) return;
    // p' = c + s (p - c) + d in plan, y' = s y: one similarity for the vertices, the poses, the
    // skeleton's place matrix (the palette follows the moved vertices), the turret pivot and anchors.
    const float s = scale, tx = cx * (1 - s) + dx, tz = cz * (1 - s) + dz;
    auto apply = [&](float* p) {
        p[0] = s * p[0] + tx;
        p[1] = s * p[1];
        p[2] = s * p[2] + tz;
    };
    for (auto* part : {&m.body, &m.turret, &m.shadow, &m.house, &m.lodBody, &m.lodTurret, &m.lodHouse})
        for (auto& v : part->tris) apply(v.pos);
    for (auto& part : m.bodyPoses)
        for (auto& v : part.tris) apply(v.pos);
    float* pl = m.skeleton.place;  // place = S * place (column-major: rows 0..2 of every column)
    for (int c = 0; c < 4; ++c) {
        pl[c * 4 + 0] = s * pl[c * 4 + 0] + tx * pl[c * 4 + 3];
        pl[c * 4 + 1] = s * pl[c * 4 + 1];
        pl[c * 4 + 2] = s * pl[c * 4 + 2] + tz * pl[c * 4 + 3];
    }
    apply(m.turretPivot);
    for (auto& an : m.anchors) apply(an.pos);
}

// D2K_MODEL_FIT_REPORT=1: per building model, how far its geometry reaches past its occupied cells
// (px, per side; "tall" = only parts more than 2 px above the ground) and the height of anything
// standing on a cell of the art box the building does not occupy.
void footprintReport(const formats::Model3D& m, const formats::BuildingTemplate& t, const std::string& key) {
    float ox, oz;
    int cx0, cy0, cx1, cy1;
    footprintOrigin(t, ox, oz, cx0, cy0, cx1, cy1);
    const float f[4] = {float(cx0 * 32) - ox, float((cx1 + 1) * 32) - ox, float(cy0 * 32) - oz, float((cy1 + 1) * 32) - oz};
    float all[4] = {0, 0, 0, 0}, tall[4] = {0, 0, 0, 0};  // W E N S
    float freeTop = 0;
    for (const auto* part : {&m.body, &m.turret, &m.house})
        for (const auto& v : part->tris) {
            const float o[4] = {f[0] - v.pos[0], v.pos[0] - f[1], f[2] - v.pos[2], v.pos[2] - f[3]};
            for (int k = 0; k < 4; ++k) {
                all[k] = std::max(all[k], o[k]);
                if (v.pos[1] > 2) tall[k] = std::max(tall[k], o[k]);
            }
            const int cx = int(std::floor((v.pos[0] + ox) / 32)), cy = int(std::floor((v.pos[2] + oz) / 32));
            if (cx >= cx0 && cy >= cy0 && cx <= cx1 && cy <= cy1 && !(t.tilesOccupiedAll & (1u << (cy * 4 + cx))) && v.pos[1] > 2) {
                const float ix = v.pos[0] + ox - float(cx * 32), iz = v.pos[2] + oz - float(cy * 32);
                freeTop = std::max(freeTop, std::min({ix, 32 - ix, iz, 32 - iz}));
            }
        }
    SDL_Log("3D models: fit %-28s cells %dx%d mask %04x solid %04x  over W/E/N/S %5.1f %5.1f %5.1f %5.1f  tall %5.1f %5.1f %5.1f %5.1f  free-cell depth %.1f",
            key.c_str(), cx1 - cx0 + 1, cy1 - cy0 + 1, unsigned(t.tilesOccupiedAll), unsigned(t.tilesOccupiedSolid), double(all[0]), double(all[1]), double(all[2]),
            double(all[3]), double(tall[0]), double(tall[1]), double(tall[2]), double(tall[3]), double(freeTop));
}

// Column-major helpers (math3d.hpp layout).
Mat4 translate(float x, float y, float z) {
    Mat4 m;
    m.m[12] = x;
    m.m[13] = y;
    m.m[14] = z;
    return m;
}
// Turn by `a` radians clockwise as seen from above (x east, z south): north -> east.
Mat4 yawM(float a) {
    const float c = std::cos(a), s = std::sin(a);
    Mat4 m;
    m.m[0] = c;   // x' = c x - s z
    m.m[2] = s;   // z' = s x + c z
    m.m[8] = -s;
    m.m[10] = c;
    return m;
}
// Pitch about the model's x axis (east at facing 0): + lifts the nose (-z, north at facing 0).
Mat4 pitchM(float a) {
    const float c = std::cos(a), s = std::sin(a);
    Mat4 m;
    m.m[5] = c;   // y' = c y - s z
    m.m[6] = s;   // z' = s y + c z
    m.m[9] = -s;
    m.m[10] = c;
    return m;
}
// Roll about the model's z axis (the hull's long axis): + lowers the right side (+x).
Mat4 rollM(float a) {
    const float c = std::cos(a), s = std::sin(-a);
    Mat4 m;
    m.m[0] = c;   // x' = c x - s y
    m.m[1] = s;   // y' = s x + c y
    m.m[4] = -s;
    m.m[5] = c;
    return m;
}
Mat4 scaleY(float k) {
    Mat4 m;
    m.m[5] = k;
    return m;
}
Mat4 scaleXYZ(float x, float y, float z) {
    Mat4 m;
    m.m[0] = x;
    m.m[5] = y;
    m.m[10] = z;
    return m;
}
// Squashed by k towards the height y0 (a building's shadow caster during its build-up).
// D2K_BUILDING_DEATH_FADE=0 (A/B): the old pop at the removal tick.
bool deathFadeOff() {
    static const bool off = [] { const char* e = std::getenv("D2K_BUILDING_DEATH_FADE"); return e && *e == '0'; }();
    return off;
}
Mat4 squashAbove(float y0, float k) {
    if (k >= 1) return Mat4{};
    return translate(0, y0, 0) * scaleY(k) * translate(0, -y0, 0);
}
// Rotation taking +y to the unit vector n (ground slope).
Mat4 tiltTo(const Vec3& n) {
    const Vec3 up{0, 1, 0};
    const Vec3 ax = cross(up, n);
    const float s = length(ax), c = n.y;
    Mat4 m;
    if (s < 1e-5f) return m;
    const Vec3 k = ax * (1.0f / s);
    const float t = 1 - c;
    // Rodrigues, column-major: m[col*4 + row].
    m.m[0] = c + k.x * k.x * t;
    m.m[1] = k.y * k.x * t + k.z * s;
    m.m[2] = k.z * k.x * t - k.y * s;
    m.m[4] = k.x * k.y * t - k.z * s;
    m.m[5] = c + k.y * k.y * t;
    m.m[6] = k.z * k.y * t + k.x * s;
    m.m[8] = k.x * k.z * t + k.y * s;
    m.m[9] = k.y * k.z * t - k.x * s;
    m.m[10] = c + k.z * k.z * t;
    return m;
}
// Rotation by `a` radians about the unit axis k (Rodrigues, column-major).
Mat4 axisAngleM(const Vec3& k, float a) {
    const float c = std::cos(a), s = std::sin(a), t = 1 - c;
    Mat4 m;
    m.m[0] = c + k.x * k.x * t;
    m.m[1] = k.y * k.x * t + k.z * s;
    m.m[2] = k.z * k.x * t - k.y * s;
    m.m[4] = k.x * k.y * t - k.z * s;
    m.m[5] = c + k.y * k.y * t;
    m.m[6] = k.z * k.y * t + k.x * s;
    m.m[8] = k.x * k.z * t + k.y * s;
    m.m[9] = k.y * k.z * t - k.x * s;
    m.m[10] = c + k.z * k.z * t;
    return m;
}
float facingAngle(int facing) { return float(facing & 31) * (kTwoPi / 32); }
float facingAngle(float facing) { return facing * (kTwoPi / 32); }

}  // namespace

ModelRenderer::ModelRenderer(const formats::Templates& t, const formats::HouseColours& colours)
    : t_(t), colours_(colours), unitModel_(formats::kMaxUnitTypes, -1), buildingModel_(formats::kMaxBuildingTypes, -1) {
    // Infantry poses blend between the original frames (models.hpp smoothAnim_); D2K_MODERN_ANIM=0 = the
    // original's steps (one pose per 2D frame).
    if (const char* e = std::getenv("D2K_MODERN_ANIM")) smoothAnim_ = e[0] != '0';
    // D2K_ANIM_OFF=1: every model in its rest pose (A/B measurements of the skinning cost).
    if (const char* e = std::getenv("D2K_ANIM_OFF")) animOff_ = e[0] == '1';
    // D2K_BUILDING_LIFE_OFF=1: no building life (docs/3d-mode.md "Building life").
    if (const char* e = std::getenv("D2K_BUILDING_LIFE_OFF")) lifeOff_ = e[0] == '1';
    // Reimagined models: D2K_MODEL_LOD=px (simplified-version threshold), D2K_PBR="normal green spec env ao"
    // (model_pbr_fs strengths, 1 = as authored; green -1 flips the normal map's y).
    if (const char* e = std::getenv("D2K_MODEL_LOD")) lodPxPerTile_ = std::strtof(e, nullptr);
    if (const char* e = std::getenv("D2K_PBR"))
        std::sscanf(e, "%f %f %f %f %f", &pbrK_[0], &pbrK_[1], &pbrK_[2], &pbrK_[3], &pbrK_[4]);
}

void ModelRenderer::account() {
    std::int64_t geom = 0, img = 0;
    auto part = [&](const formats::MeshPart& p) {
        geom += std::int64_t(p.tris.capacity() * sizeof(formats::MeshVertex) + p.slimPos.capacity() * sizeof(float));
    };
    for (const auto& m : models_) {
        for (const auto* p : {&m.body, &m.turret, &m.shadow, &m.house, &m.lodBody, &m.lodTurret, &m.lodHouse}) part(*p);
        for (const auto& p : m.bodyPoses) part(p);
        img += std::int64_t((m.texture.capacity() + m.pbrTexture.capacity() + m.normalTexture.capacity()) * 4);
        img += std::int64_t(m.colorTex.data.capacity() + m.pbrTex.data.capacity() + m.nrmTex.data.capacity());
    }
    using render::mem::Cat;
    render::mem::add(Cat::ModelCpuGeometry, geom - countedCpuGeom_);
    render::mem::add(Cat::ModelCpuImages, img - countedCpuImg_);
    render::mem::add(Cat::ModelGpuTextures, gpuTexBytes_ - countedGpuTex_);
    render::mem::add(Cat::ModelGpuBuffers, gpuBufBytes_ - countedGpuBuf_);
    countedCpuGeom_ = geom;
    countedCpuImg_ = img;
    countedGpuTex_ = gpuTexBytes_;
    countedGpuBuf_ = gpuBufBytes_;
}

ModelRenderer::~ModelRenderer() {
    releaseGpu();
    models_.clear();
    account();
    if (dev_) {
        if (meshPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, meshPipe_);
        if (shadowPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, shadowPipe_);
        if (projShadowPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, projShadowPipe_);
        if (depthPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, depthPipe_);
        if (viewDepthPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, viewDepthPipe_);
        if (walkPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, walkPipe_);
        if (meshOpaquePipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, meshOpaquePipe_);
        for (SDL_GPUGraphicsPipeline* p : {pbrPipe_, pbrOpaquePipe_, pbrWalkPipe_})
            if (p) SDL_ReleaseGPUGraphicsPipeline(dev_, p);
        if (nearest_) SDL_ReleaseGPUSampler(dev_, nearest_);
        if (linear_) SDL_ReleaseGPUSampler(dev_, linear_);
        if (white_) SDL_ReleaseGPUTexture(dev_, white_);
    }
}

void ModelRenderer::releaseGpu() {
    if (!dev_) return;
    for (auto& g : gpu_)
        for (SDL_GPUTexture* t : {g.tex, g.pbrTex, g.nrmTex})
            if (t) SDL_ReleaseGPUTexture(dev_, t);
    gpu_.clear();
    hangPair_.clear();
    for (const Page& pg : pages_)
        for (SDL_GPUBuffer* b : {pg.vb, pg.ib})
            if (b) SDL_ReleaseGPUBuffer(dev_, b);
    pages_.clear();
    if (palette_) SDL_ReleaseGPUBuffer(dev_, palette_);
    if (paletteTb_) SDL_ReleaseGPUTransferBuffer(dev_, paletteTb_);
    lightFallback_.release();
    palette_ = nullptr;
    paletteTb_ = nullptr;
    paletteCap_ = 0;
    uploadedModels_ = 0;
    gpuTexBytes_ = gpuBufBytes_ = 0;
    account();
}

int ModelRenderer::unitModels() const {
    return int(std::count_if(unitModel_.begin(), unitModel_.end(), [](int i) { return i >= 0; }));
}
int ModelRenderer::buildingModels() const {
    return int(std::count_if(buildingModel_.begin(), buildingModel_.end(), [](int i) { return i >= 0; }));
}
// A pending type (in the pack, read when it first appears: loadPending) counts: the model pass draws it.
bool ModelRenderer::spriteInfantry(int type) const {
    return infantrySprites_ && type >= 0 && type < formats::kMaxUnitTypes && t_.bin.units[type].isInfantry != 0;
}
bool ModelRenderer::hasUnitModel(int type) const {
    return active() && type >= 0 && type < int(unitModel_.size()) && !spriteInfantry(type) &&
           (unitModel_[std::size_t(type)] >= 0 || (std::size_t(type) < unitPending_.size() && unitPending_[std::size_t(type)]));
}
bool ModelRenderer::unitTrackContact(int type, TrackContact& out) const {
    if (!active() || type < 0 || type >= int(unitModel_.size())) return false;
    const int m = unitModel_[std::size_t(type)];
    return m >= 0 && std::size_t(m) < contacts_.size() && trackContactFromGear(contacts_[std::size_t(m)], out);
}
bool ModelRenderer::hasBuildingModel(int type) const {
    return active() && type >= 0 && type < int(buildingModel_.size()) &&
           (buildingModel_[std::size_t(type)] >= 0 || (std::size_t(type) < bldPending_.size() && bldPending_[std::size_t(type)]));
}
int ModelRenderer::buildingGlowBlink(int type) const {
    if (!hasBuildingModel(type)) return 0;
    const std::size_t m = std::size_t(buildingModel_[std::size_t(type)]);
    return m < glowBlink_.size() ? glowBlink_[m] : 0;
}

// The built-in model pack "new": assets/models (our own procedural models, tools/models/), found
// next to the executable / in the .app's Resources (SDL_GetBasePath and up to 5 parents) or under
// the working directory. Layout: unit/*.glb, building/*.glb, models.ini.
static std::string builtInModelsDir() {
    auto ok = [](const fs::path& p) {
        std::error_code ec;
        return fs::is_directory(p / "unit", ec) || fs::is_directory(p / "building", ec);
    };
    if (const char* base = SDL_GetBasePath()) {
        fs::path p(base);
        for (int up = 0; up < 6 && !p.empty(); ++up) {
            if (ok(p / "assets" / "models")) return (p / "assets" / "models").string();
            if (p == p.parent_path()) break;
            p = p.parent_path();
        }
    }
    std::error_code ec;
    const fs::path c = fs::current_path(ec) / "assets" / "models";
    return ok(c) ? c.string() : std::string();
}

float ModelRenderer::unitModelHeight(int type) const {
    if (!hasUnitModel(type)) return -1;
    const int m = unitModel_[std::size_t(type)];
    if (m < 0 || m >= int(modelTop_.size())) return -1;
    // (Infantry size: as drawn - unitPlacement grows the soldier about his feet.)
    return modelTop_[std::size_t(m)] * (t_.bin.units[type].isInfantry ? infantryScale_ : 1.0f);
}
float ModelRenderer::buildingModelHeight(int type) const {
    if (!hasBuildingModel(type)) return -1;
    const int m = buildingModel_[std::size_t(type)];
    return m >= 0 && m < int(modelTop_.size()) ? modelTop_[std::size_t(m)] : -1;
}

std::vector<std::string> ModelRenderer::availablePacks() {
    std::vector<std::string> names;
    const bool builtIn = !builtInModelsDir().empty();
    for (const auto& d : render::ArtPack::searchDirs()) {
        std::error_code ec;
        formats::forEachDirEntry(d, [&](const fs::directory_entry& e) {
            if (e.is_directory(ec) && fs::is_directory(e.path() / "models", ec)) names.push_back(e.path().filename().string());
        });
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    // The Reimagined pack only overlays another pack (setOverlayPack): not a choice of its own.
    names.erase(std::remove(names.begin(), names.end(), std::string(kReimaginedPack)), names.end());
    if (builtIn && std::find(names.begin(), names.end(), kBuiltInPack) == names.end())
        names.insert(names.begin(), kBuiltInPack);
    return names;
}

std::string ModelRenderer::packPath(const std::string& name) {
    for (const auto& d : render::ArtPack::searchDirs()) {
        std::error_code ec;
        if (!name.empty() && fs::is_directory(fs::path(d) / name / "models", ec)) return (fs::path(d) / name).string();
    }
    if (name == kBuiltInPack) return builtInModelsDir();
    if (name.empty()) {  // the OpenD2K 3D art pack (models + redesigned frames) before the built-in models
        if (const std::string full = render::ArtPack::threeDPack(); !full.empty()) return packPath(full);
        const auto all = availablePacks();
        if (!all.empty()) return packPath(all.front());
    }
    return {};
}

bool ModelRenderer::load(Source s, const std::string& ps1Image, const std::string& packDir) {
    releaseGpu();
    models_.clear();
    modelTop_.clear();
    decks_.clear();
    roofs_.clear();
    anim_.clear();
    glowBlink_.clear();
    poseCache_.clear();
    frameSlots_.clear();
    dockTip_.clear();
    assembly_.clear();
    wheels_.clear();
    pickBoxes_.clear();
    fitted_.clear();
    crateModel_ = -1;
    loadedFiles_.clear();
    pre_.clear();
    std::fill(unitModel_.begin(), unitModel_.end(), -1);
    std::fill(buildingModel_.begin(), buildingModel_.end(), -1);
    unitPending_.assign(formats::kMaxUnitTypes, 0);
    bldPending_.assign(formats::kMaxBuildingTypes, 0);
    source_ = s;
    if (s == Source::Sprites) return true;
    std::vector<std::string> unitKey(formats::kMaxUnitTypes), bldName(formats::kMaxBuildingTypes),
        bldGroup(formats::kMaxBuildingTypes);
    for (int i = 0; i < formats::kMaxUnitTypes; ++i) {
        const int g = t_.bin.units[i].unitGroup;
        if (g >= 0 && g < formats::kMaxUnitTypes) unitKey[std::size_t(i)] = t_.bin.unitGroupNames[g];
    }
    for (int i = 0; i < formats::kMaxBuildingTypes; ++i) {
        bldName[std::size_t(i)] = t_.bin.buildingNames[i];
        const int g = t_.bin.buildings[i].buildingGroup;
        if (g >= 0 && g < formats::kMaxBuildingTypes) bldGroup[std::size_t(i)] = t_.bin.buildingGroupNames[g];
    }
    // A community campaign's Templates.bin (setModelKeys): the matching base type's name / group;
    // both empty = its own art, no model.
    std::vector<std::string> unitName(formats::kMaxUnitTypes);
    for (int i = 0; i < formats::kMaxUnitTypes; ++i) unitName[std::size_t(i)] = t_.bin.unitNames[i];
    int keyed = 0, own = 0;
    for (std::size_t i = 0; i < keyUnitName_.size() && i < keyUnitGroup_.size() && i < unitName.size(); ++i) {
        keyed += (keyUnitName_[i] != unitName[i] || keyUnitGroup_[i] != unitKey[i]) && i < t_.bin.unitCount;
        own += keyUnitName_[i].empty() && keyUnitGroup_[i].empty() && i < t_.bin.unitCount;
        unitName[i] = keyUnitName_[i];
        unitKey[i] = keyUnitGroup_[i];
    }
    for (std::size_t i = 0; i < keyBldName_.size() && i < keyBldGroup_.size() && i < bldName.size(); ++i) {
        keyed += (keyBldName_[i] != bldName[i] || keyBldGroup_[i] != bldGroup[i]) && i < t_.bin.buildingCount;
        own += keyBldName_[i].empty() && keyBldGroup_[i].empty() && i < t_.bin.buildingCount;
        bldName[i] = keyBldName_[i];
        bldGroup[i] = keyBldGroup_[i];
    }
    if (keyed)
        SDL_Log("3D models: campaign templates - %d types looked up by their base type, %d with the campaign's own art (no model)",
                keyed - own, own);
    if (s == Source::Ps1) {
        formats::ps1::Disc disc;
        std::string err;
        if (ps1Image.empty() || !disc.open(ps1Image)) {
            SDL_Log("3D models: no PS1 disc image (%s)", ps1Image.empty() ? "not set" : disc.error().c_str());
            return false;
        }
        if (!formats::ps1::loadModels(disc, models_, err)) {
            SDL_Log("3D models: PS1 disc: %s", err.c_str());
            models_.clear();
            return false;
        }
        auto find = [&](const std::string& n) {
            for (std::size_t i = 0; i < models_.size(); ++i)
                if (models_[i].name == n) return int(i);
            return -1;
        };
        for (int i = 0; i < formats::kMaxUnitTypes; ++i)
            if (!unitKey[std::size_t(i)].empty()) unitModel_[std::size_t(i)] = find(formats::ps1::modelForUnit(unitKey[std::size_t(i)]));
        for (int i = 0; i < formats::kMaxBuildingTypes; ++i)
            if (!bldGroup[std::size_t(i)].empty())
                buildingModel_[std::size_t(i)] = find(formats::ps1::modelForBuilding(bldName[std::size_t(i)], bldGroup[std::size_t(i)]));
    } else {
        // glTF pack: the files are resolved now, read only for the types this game wants (setWanted: the
        // types on the map and the houses in play; everything without it); the others are read the
        // first time one of them shows up (loadPending, docs/memory.md).
        std::error_code ec0;  // art packs: <pack>/models/...; the built-in pack: assets/models/...
        packDir_ = packDir;
        root_ = (fs::is_directory(fs::path(packDir) / "models", ec0) ? fs::path(packDir) / "models" : fs::path(packDir)).string();
        baseAdjust_ = readAdjust(fs::path(packDir) / "models.ini");
        // The Reimagined overlay pack (setOverlayPack): its file of a key wins; its models.ini section too,
        // else the main pack's (the same design: same anchors / fit).
        overlayRoot_ = overlayDir_.empty() ? std::string() : (fs::path(overlayDir_) / "models").string();
        overlayAdjust_ = overlayDir_.empty() ? std::map<std::string, GltfAdjust>{} : readAdjust(fs::path(overlayDir_) / "models.ini");
        overlayModels_ = 0;
        rUnitName_ = unitName;
        rUnitKey_ = unitKey;
        rBldName_ = bldName;
        rBldGroup_ = bldGroup;
        // Reading a .glb (parse + PNG decode + texture compression) is most of the load time: every file
        // the wanted types can ask for is read up front on worker threads, then taken in type order.
        std::vector<std::pair<std::string, std::string>> want;  // (file, adjust key)
        std::set<std::string> seenFiles;
        auto add = [&](const char* kind, const std::string& key) {
            if (key.empty()) return;
            const std::string f = fileFor(kind, key);
            std::error_code ec;
            if (fs::exists(f, ec) && seenFiles.insert(f).second) want.emplace_back(f, key);
        };
        auto hasFile = [&](const char* kind, const std::string& a, const std::string& b) {
            std::error_code ec;
            return (!a.empty() && fs::exists(fileFor(kind, a), ec)) || (!b.empty() && fs::exists(fileFor(kind, b), ec));
        };
        for (int i = 0; i < formats::kMaxUnitTypes; ++i)
            if (wantedUnit(i)) {
                add("unit", underscored(unitName[std::size_t(i)]));
                add("unit", unitKey[std::size_t(i)]);
            }
        for (int i = 0; i < formats::kMaxBuildingTypes; ++i)
            if (wantedBuilding(i)) {
                add("building", underscored(bldName[std::size_t(i)]));
                add("building", bldGroup[std::size_t(i)]);
            }
        readAhead(want);
        for (int i = 0; i < formats::kMaxUnitTypes; ++i) {
            if (wantedUnit(i)) resolveUnit(i);
            else unitPending_[std::size_t(i)] = hasFile("unit", underscored(unitName[std::size_t(i)]), unitKey[std::size_t(i)]);
        }
        for (int i = 0; i < formats::kMaxBuildingTypes; ++i) {
            if (wantedBuilding(i)) resolveBuilding(i);
            else bldPending_[std::size_t(i)] = hasFile("building", underscored(bldName[std::size_t(i)]), bldGroup[std::size_t(i)]);
        }
        {
            const std::string cf = fileFor("prop", "CRATE");
            std::error_code ec;
            if (fs::exists(cf, ec)) {
                readAhead({{cf, "CRATE"}});
                crateModel_ = getModel("prop", "CRATE");
            }
        }
        pre_.clear();
    }
    finishModels(0);
    anyPending_ = std::count(unitPending_.begin(), unitPending_.end(), 1) + std::count(bldPending_.begin(), bldPending_.end(), 1) > 0;
    const int pending = int(std::count(unitPending_.begin(), unitPending_.end(), 1) + std::count(bldPending_.begin(), bldPending_.end(), 1));
    SDL_Log("3D models: %s, %d models, %d unit types, %d building types%s", s == Source::Ps1 ? "PS1 disc" : packDir.c_str(),
            int(models_.size()), unitModels(), buildingModels(),
            pending ? (" (" + std::to_string(pending) + " more types read when they appear)").c_str() : "");
    account();
    render::mem::releaseFreeMemory();  // the decoded images (freed once compressed) and the parse buffers
    return !models_.empty() || pending > 0;
}

// The before / after check of a test redesign (docs/3d-models.md "Wind trap redesign (test)"): the Reimagined pack
// may keep the previous version of a model beside the new one, as <pack>/models/<kind>/previous/KEY.glb (+
// KEY_lod1.glb). D2K_MODEL_PREVIOUS=KEY[,KEY...] (or "all") shows those instead; D2K_WINDTRAP_OLD=1 is short for
// D2K_MODEL_PREVIOUS=ATREIDES_WIND_TRAP. A key named there (not "all") without a previous/ file is taken from the
// main pack: the model shown before the Reimagined pack had that key (HARKONNEN_WIND_TRAP). Without the variables
// nothing changes.
static bool wantsPrevious(const std::string& key, bool named = false) {  // named: by its key, not by "all"
    static const std::string list = [] {
        std::string l;
        if (const char* e = std::getenv("D2K_MODEL_PREVIOUS")) l = e;
        if (const char* e = std::getenv("D2K_WINDTRAP_OLD"); e && e[0] == '1') l += ",ATREIDES_WIND_TRAP";
        return "," + l + ",";
    }();
    if (list.size() <= 2) return false;
    return (!named && list.find(",all,") != std::string::npos) || list.find("," + key + ",") != std::string::npos;
}

std::string ModelRenderer::fileFor(const char* kind, const std::string& key) const {
    std::error_code ec;
    if (!overlayRoot_.empty()) {
        if (wantsPrevious(key)) {
            const fs::path p = fs::path(overlayRoot_) / kind / "previous" / (key + ".glb");
            if (fs::exists(p, ec)) return p.string();
            if (const fs::path m = fs::path(root_) / kind / (key + ".glb"); wantsPrevious(key, true) && fs::exists(m, ec))
                return m.string();
        }
        const fs::path f = fs::path(overlayRoot_) / kind / (key + ".glb");
        if (fs::exists(f, ec)) return f.string();
    }
    const fs::path own = fs::path(root_) / kind / (key + ".glb");
    // Props (the crate) are our own built-in models: the art pack may override them, else the built-in pack's.
    if (std::strcmp(kind, "prop") == 0 && !fs::exists(own, ec)) {
        const std::string b = builtInModelsDir();
        if (!b.empty()) return (fs::path(b) / kind / (key + ".glb")).string();
    }
    return own.string();
}

bool ModelRenderer::isOverlay(const std::string& file) const {
    if (overlayRoot_.empty()) return false;
    const fs::path dir = fs::path(file).parent_path();
    return dir.parent_path() == fs::path(overlayRoot_) ||
           (dir.filename() == "previous" && dir.parent_path().parent_path() == fs::path(overlayRoot_));
}

// models.ini adjustments of a key as read from file f
GltfAdjust ModelRenderer::adjustFor(const std::string& file, const std::string& key) const {
    if (isOverlay(file))
        if (const auto o = overlayAdjust_.find(key); o != overlayAdjust_.end()) return o->second;
    const auto b = baseAdjust_.find(key);
    return b != baseAdjust_.end() ? b->second : GltfAdjust{};
}

void ModelRenderer::readAhead(const std::vector<std::pair<std::string, std::string>>& want) {
    std::vector<std::pair<std::string, std::string>> todo;
    for (const auto& w : want)
        if (!loadedFiles_.count(w.first) && !pre_.count(w.first)) {
            pre_[w.first];
            todo.push_back(w);
        }
    std::atomic<std::size_t> next{0};
    auto worker = [&] {
        for (std::size_t j; (j = next.fetch_add(1)) < todo.size();) {
            PreRead& r = pre_[todo[j].first];  // the map is not modified any more: lookups only
            GltfAdjust a = adjustFor(todo[j].first, todo[j].second);
            a.prepareTextures = true;
            a.texCaps = texCaps_;
            r.ok = loadGltfModel(todo[j].first, a, r.m, r.err);
            r.done = true;
        }
    };
    const unsigned n = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < n && t < todo.size(); ++t) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
}

int ModelRenderer::getModel(const char* kind, const std::string& key) {
    if (key.empty()) return -1;
    const std::string f = fileFor(kind, key);
    std::error_code ec;
    if (!fs::exists(f, ec)) return -1;
    if (auto it = loadedFiles_.find(f); it != loadedFiles_.end()) return it->second;
    formats::Model3D m;
    std::string err;
    GltfAdjust adj = adjustFor(f, key);
    adj.prepareTextures = true;
    adj.texCaps = texCaps_;
    const bool overlay = isOverlay(f);
    bool ok = false;
    if (auto p = pre_.find(f); p != pre_.end() && p->second.done) {
        ok = p->second.ok;
        m = std::move(p->second.m);
        err = std::move(p->second.err);
        pre_.erase(p);
    } else {
        ok = loadGltfModel(f, adj, m, err);
    }
    if (!ok) {
        SDL_Log("3D models: %s", err.c_str());
        return loadedFiles_[f] = -1;
    }
    m.name = key;
    if (overlay) {  // its simplified version: same nodes, UVs and textures (geometry only)
        ++overlayModels_;
        const fs::path lf = fs::path(f).parent_path() / (key + "_lod1.glb");
        if (fs::exists(lf, ec)) {
            GltfAdjust ga = adj;
            ga.geometryOnly = true;
            formats::Model3D l;
            std::string lerr;
            if (loadGltfModel(lf.string(), ga, l, lerr)) {
                m.lodBody = std::move(l.body);
                m.lodTurret = std::move(l.turret);
                m.lodHouse = std::move(l.house);
            } else {
                SDL_Log("3D models: %s", lerr.c_str());
            }
        }
        SDL_Log("3D models: %s from the Reimagined pack (%zu triangles%s%s)", key.c_str(),
                (m.body.tris.size() + m.turret.tris.size() + m.house.tris.size()) / 3, m.hasPbrMaps() ? ", PBR maps" : "",
                m.lodBody.empty() ? "" : (", simplified " + std::to_string((m.lodBody.tris.size() + m.lodTurret.tris.size() + m.lodHouse.tris.size()) / 3)).c_str());
    }
    models_.push_back(std::move(m));
    const int mi = int(models_.size()) - 1;
    anim_.resize(models_.size());
    glowBlink_.resize(models_.size(), 0);
    glowBlink_[std::size_t(mi)] = adj.glowBlink;
    // Animated infantry: the frame map next to the glb (docs/art-pipeline.md "Animated models").
    const fs::path fm = fs::path(root_) / kind / (key + ".anim.json");
    if (fs::exists(fm, ec) && !models_.back().skeleton.empty()) {
        AnimInfo& ai = anim_.back();
        if (loadFrameMap(fm.string(), ai.frameMap, err)) {
            int missing = 0;
            for (const auto& e : ai.frameMap.frames) {
                const int ia = e.anim.empty() ? -1 : models_.back().skeleton.find(e.anim);
                if (!e.anim.empty() && ia < 0) ++missing;
                ai.frameAnim.push_back(ia);
            }
            SDL_Log("3D models: %s: frame map, %zu frames, %d glTF animations%s", key.c_str(), ai.frameMap.frames.size(),
                    int(models_.back().skeleton.animations.size()),
                    missing ? " (some frames name a missing animation: rest pose)" : "");
        } else {
            SDL_Log("3D models: %s", err.c_str());
        }
    }
    if (!overlay || !loadVariants(mi, overlayDir_, key, f, adj)) loadVariants(mi, packDir_, key, f, adj);
    return loadedFiles_[f] = mi;
}

void ModelRenderer::resolveUnit(int i) {
    unitPending_[std::size_t(i)] = 0;
    int m = getModel("unit", underscored(rUnitName_[std::size_t(i)]));
    if (m < 0) m = getModel("unit", rUnitKey_[std::size_t(i)]);
    unitModel_[std::size_t(i)] = m;
}

void ModelRenderer::resolveBuilding(int i) {
    bldPending_[std::size_t(i)] = 0;
    std::string key = underscored(rBldName_[std::size_t(i)]);
    int m = getModel("building", key);
    if (m < 0) m = getModel("building", key = rBldGroup_[std::size_t(i)]);
    buildingModel_[std::size_t(i)] = m;
    // On its cells: fitted once per model, to the first template that uses it (house variants share the
    // footprint).
    if (m < 0) return;
    if (fitted_.size() <= std::size_t(m)) fitted_.resize(std::size_t(m) + 1, false);
    if (fitted_[std::size_t(m)]) return;
    fitted_[std::size_t(m)] = true;
    float dx = 0, dz = 0, sc = 1;
    fitToFootprint(models_[std::size_t(m)], t_.bin.buildings[i], adjustFor(fileFor("building", key), key), dx, dz, sc);
    if (dx != 0 || dz != 0 || sc != 1)
        SDL_Log("3D models: %s placed on its cells: moved %.1f px east, %.1f px south, scaled %.3f", key.c_str(), double(dx),
                double(dz), double(sc));
    if (const char* e = std::getenv("D2K_MODEL_FIT_REPORT"); e && e[0] == '1')
        footprintReport(models_[std::size_t(m)], t_.bin.buildings[i], key);
}

// What every model read since `first` needs besides its geometry: docking tips, decks, heights.
void ModelRenderer::finishModels(std::size_t first) {
    anim_.resize(models_.size());
    glowBlink_.resize(models_.size(), 0);
    assembly_.resize(models_.size());
    // Docking harvesters: where the unloading pipe ends (anchor fx_nozzle, else the rear-most point
    // of the last pose: the pipe fully out).
    dockTip_.resize(models_.size(), DockTip{});
    for (int i = 0; i < formats::kMaxUnitTypes; ++i) {
        const int mi = unitModel_[std::size_t(i)];
        if (mi < int(first) || t_.bin.units[i].specialBehavior != 1) continue;
        const formats::Model3D& m = models_[std::size_t(mi)];
        DockTip& d = dockTip_[std::size_t(mi)];
        if (d.valid) continue;
        for (const auto& an : m.anchors)
            if (an.name.rfind("fx_nozzle", 0) == 0) d = DockTip{true, an.pos[0], an.pos[1], an.pos[2]};
        if (d.valid) continue;
        for (std::size_t k = m.bodyPoses.size(); k-- > 0 && !d.valid;) {
            float best = -1e30f;
            for (const auto& v : m.bodyPoses[k].tris) best = std::max(best, v.pos[2]);
            double sx = 0, sy = 0;
            int n = 0;
            for (const auto& v : m.bodyPoses[k].tris)
                if (v.pos[2] > best - 0.5f) sx += v.pos[0], sy += v.pos[1], ++n;
            if (n) d = DockTip{true, float(sx / n), float(sy / n), best};  // the centre of the pipe's mouth
        }
    }
    for (const int m : buildingModel_)
        if (m >= int(first) && (std::size_t(m) >= decks_.size() || decks_[std::size_t(m)].w == 0)) buildDeck(m);
    for (std::size_t mi = modelTop_.size(); mi < models_.size(); ++mi) {
        const auto& m = models_[mi];
        float top = 0;
        for (const auto* part : {&m.body, &m.turret, &m.house})
            for (std::size_t k = 0; k < part->corners(); ++k) top = std::max(top, part->pos(k)[1]);
        modelTop_.push_back(top);
    }
}

ModelRenderer::Wanted ModelRenderer::wantedFor(const formats::Templates& t, const game::World& w) {
    Wanted r;
    r.units.assign(formats::kMaxUnitTypes, 0);
    r.buildings.assign(formats::kMaxBuildingTypes, 0);
    unsigned houses = 0;
    for (const auto& side : w.sides()) {
        bool any = false;
        for (int ui = side.firstUnit; ui >= 0; ui = side.nextObject(ui)) {
            const auto& u = side.units[std::size_t(ui)];
            if (u.type >= 0 && u.type < formats::kMaxUnitTypes) r.units[std::size_t(u.type)] = 1;
            any = true;
        }
        for (int bi = side.firstBuilding; bi >= 0; bi = side.nextObject(bi)) {
            const auto& b = side.buildings[std::size_t(bi)];
            if (b.type >= 0 && b.type < formats::kMaxBuildingTypes) r.buildings[std::size_t(b.type)] = 1;
            any = true;
        }
        if (any && side.house >= 0 && side.house < 8) houses |= 1u << side.house;
    }
    // What the houses in play can build (Templates ownerHouse), the rest when it first appears.
    for (int i = 0; i < int(t.bin.unitCount) && i < formats::kMaxUnitTypes; ++i)
        if (t.bin.units[i].ownerHouse & houses) r.units[std::size_t(i)] = 1;
    for (int i = 0; i < int(t.bin.buildingCount) && i < formats::kMaxBuildingTypes; ++i)
        if (t.bin.buildings[i].ownerHouse & houses) r.buildings[std::size_t(i)] = 1;
    return r;
}

bool ModelRenderer::loadPending(const game::World& w) {
    if (source_ != Source::Pack) return false;
    std::vector<int> units, buildings;
    for (const auto& side : w.sides()) {
        for (int ui = side.firstUnit; ui >= 0; ui = side.nextObject(ui)) {
            const int t = side.units[std::size_t(ui)].type;
            if (t >= 0 && t < formats::kMaxUnitTypes && unitPending_[std::size_t(t)] &&
                std::find(units.begin(), units.end(), t) == units.end())
                units.push_back(t);
        }
        for (int bi = side.firstBuilding; bi >= 0; bi = side.nextObject(bi)) {
            const int t = side.buildings[std::size_t(bi)].type;
            if (t >= 0 && t < formats::kMaxBuildingTypes && bldPending_[std::size_t(t)] &&
                std::find(buildings.begin(), buildings.end(), t) == buildings.end())
                buildings.push_back(t);
        }
    }
    if (units.empty() && buildings.empty()) return false;
    const Uint64 t0 = SDL_GetTicks();
    const std::size_t first = models_.size();
    std::vector<std::pair<std::string, std::string>> want;
    for (const int i : units)
        for (const std::string& k : {underscored(rUnitName_[std::size_t(i)]), rUnitKey_[std::size_t(i)]})
            if (!k.empty()) want.emplace_back(fileFor("unit", k), k);
    for (const int i : buildings)
        for (const std::string& k : {underscored(rBldName_[std::size_t(i)]), rBldGroup_[std::size_t(i)]})
            if (!k.empty()) want.emplace_back(fileFor("building", k), k);
    std::error_code ec;
    want.erase(std::remove_if(want.begin(), want.end(), [&](const auto& p) { return !fs::exists(p.first, ec); }), want.end());
    readAhead(want);
    for (const int i : units) resolveUnit(i);
    for (const int i : buildings) resolveBuilding(i);
    pre_.clear();
    finishModels(first);
    SDL_Log("3D models: %zu unit + %zu building types appeared, %zu models read in %llu ms", units.size(), buildings.size(),
            models_.size() - first, (unsigned long long)(SDL_GetTicks() - t0));
    account();
    return models_.size() > first;
}

// Pose variants of a model (docs/3d-models.md "Animation"): <pack>/variants/KEY_poseNN.glb (the
// building generators, tools/models/atreides_kit.py), KEY_unloadNN.glb (the harvester's unload
// poses, tools/models/harvester_v1.py) and KEY_rowNN.glb (unit art animation row NN, e.g. the
// ornithopter's wing beat, tools/models/atreides_ornithopter.py), NN = the pose. A variant whose
// nodes moved becomes key NN of the model's "pose" animation (STEP, NN / 24 s); one whose nodes are
// unchanged but whose meshes differ (the harvester: one merged body) becomes a body mesh variant
// (Model3D::bodyPoses). Optional <pack>/variants/KEY.spec.json or spec.json (with "key": KEY):
// which pose each building overlay frame / silo fill level / unit art row shows (else pose =
// frame - 1, frame 0 = rest; rows: pose = row).
bool ModelRenderer::loadVariants(int mi, const std::string& packDir, const std::string& key, const std::string& glbPath,
                                 const GltfAdjust& adj) {
    formats::Model3D& m = models_[std::size_t(mi)];
    AnimInfo& ai = anim_[std::size_t(mi)];
    std::error_code ec;
    fs::path vdir = fs::path(packDir) / "variants";
    if (!fs::is_directory(vdir, ec)) vdir = fs::path(packDir) / "models" / "variants";
    if (!fs::is_directory(vdir, ec)) return false;
    for (const char* spec : {"KEY.spec.json", "spec.json"}) {
        const std::string name = std::string(spec) == "spec.json" ? spec : key + ".spec.json";
        if (loadPoseSpec((vdir / name).string(), key, ai.animFrames, ai.levels, ai.rowPoses)) break;
    }
    std::map<int, fs::path> files;
    bool rowFiles = false;
    formats::forEachDirEntry(vdir, [&](const fs::directory_entry& e) {
        const std::string n = e.path().filename().string();
        for (const char* tag : {"_pose", "_unload", "_row"}) {
            const std::string pre = key + tag;
            if (n.size() == pre.size() + 6 && n.compare(0, pre.size(), pre) == 0 && n.compare(n.size() - 4, 4, ".glb") == 0 &&
                std::isdigit(static_cast<unsigned char>(n[pre.size()])) && std::isdigit(static_cast<unsigned char>(n[pre.size() + 1]))) {
                files[std::atoi(n.c_str() + pre.size())] = e.path();
                rowFiles |= std::string_view(tag) == "_row";
            }
        }
    });
    if (files.empty()) return false;
    ai.rows = rowFiles || !ai.rowPoses.empty();
    std::vector<std::string> names;
    if (!loadGltfNodeNames(glbPath, names) || names.size() != m.skeleton.nodes.size()) return true;
    auto& sk = m.skeleton;
    const int count = files.rbegin()->first + 1;
    std::vector<std::vector<float>> nodePose(static_cast<std::size_t>(count));  // 10 floats per node, empty = rest
    std::vector<char> moved(sk.nodes.size(), 0);
    int nodeVariants = 0, meshVariants = 0;
    for (const auto& [k, path] : files) {
        std::vector<float> trs;
        std::string err;
        if (!loadGltfNodeTrs(path.string(), names, trs, err)) {
            SDL_Log("3D models: %s", err.c_str());
            continue;
        }
        bool any = false;
        for (std::size_t n = 0; n < sk.nodes.size(); ++n) {
            const auto& r = sk.nodes[n];
            const float rest[10] = {r.t[0], r.t[1], r.t[2], r.r[0], r.r[1], r.r[2], r.r[3], r.s[0], r.s[1], r.s[2]};
            for (int c = 0; c < 10; ++c)
                if (std::abs(trs[n * 10 + std::size_t(c)] - rest[c]) > 1e-5f) {
                    moved[n] = 1;
                    any = true;
                    break;
                }
        }
        if (any) {
            nodePose[std::size_t(k)] = std::move(trs);
            ++nodeVariants;
            continue;
        }
        GltfAdjust ga = adj;
        ga.geometryOnly = true;
        formats::Model3D v;
        if (!loadGltfModel(path.string(), ga, v, err)) {
            SDL_Log("3D models: %s", err.c_str());
            continue;
        }
        if (m.bodyPoses.size() < std::size_t(count)) m.bodyPoses.resize(std::size_t(count));
        m.bodyPoses[std::size_t(k)] = std::move(v.body);
        ++meshVariants;
    }
    if (nodeVariants) {
        formats::Model3D::Skeleton::Animation an;
        an.name = "pose";
        an.duration = float(count - 1) / kPoseFps;
        for (std::size_t n = 0; n < sk.nodes.size(); ++n) {
            if (!moved[n]) continue;
            const auto& r = sk.nodes[n];
            const float rest[10] = {r.t[0], r.t[1], r.t[2], r.r[0], r.r[1], r.r[2], r.r[3], r.s[0], r.s[1], r.s[2]};
            for (std::uint8_t path = 0; path < 3; ++path) {
                formats::Model3D::Skeleton::Channel ch;
                ch.node = int(n);
                ch.path = path;
                ch.step = true;
                const int off = path == 0 ? 0 : path == 1 ? 3 : 7, nc = path == 1 ? 4 : 3;
                for (int k = 0; k < count; ++k) {
                    ch.times.push_back(float(k) / kPoseFps);
                    const auto& p = nodePose[std::size_t(k)];
                    for (int c = 0; c < nc; ++c) ch.values.push_back(p.empty() ? rest[off + c] : p[n * 10 + std::size_t(off + c)]);
                }
                an.channels.push_back(std::move(ch));
            }
        }
        sk.animations.push_back(std::move(an));
        ai.poseAnim = int(sk.animations.size()) - 1;
    }
    ai.poseCount = count;
    if (ai.rows && meshVariants > 0) buildWingBeat(mi);
    SDL_Log("3D models: %s: %d pose variants (%d node poses, %d mesh poses)%s%s", key.c_str(), int(files.size()), nodeVariants,
            meshVariants, ai.rows ? ", unit art rows" : "",
            ai.animFrames.empty() && ai.levels.empty() && ai.rowPoses.empty() ? "" : ", pose spec");
    return true;
}

// Flyer motion's wing beat (docs/3d-models.md "Wing beat"): the ornithopter's three wing rows are body MESH
// variants of one merged body (wings bent in it, no wing nodes to turn), corner for corner the same triangle
// list as the main body. Its continuous beat blends them: WingBeat::kPhases poses around one beat, the wing
// position sin(phase) going through row 1 (level, the main body) to row 0's stroke end at -1 and row 2's at +1
// (positions and normals lerped piecewise, normals renormalised). The faint blur wings: the triangles that move
// between the two stroke ends (the wings) at each end, drawn translucent. Only when every row has the body's
// corner count and UVs (else the 3 original poses stay the only ones).
void ModelRenderer::buildWingBeat(int mi) {
    formats::Model3D& m = models_[std::size_t(mi)];
    AnimInfo& ai = anim_[std::size_t(mi)];
    m.bodyPoses.reserve(m.bodyPoses.size() + WingBeat::kPhases + 2);  // (the row pointers below stay valid)
    auto rowBody = [&](int row) -> const formats::MeshPart* {
        const int k = ai.rowPoses.empty() ? row : (std::size_t(row) < ai.rowPoses.size() ? ai.rowPoses[std::size_t(row)] : -1);
        if (k >= 0 && std::size_t(k) < m.bodyPoses.size() && !m.bodyPoses[std::size_t(k)].tris.empty())
            return &m.bodyPoses[std::size_t(k)];
        return &m.body;
    };
    const formats::MeshPart *lo = rowBody(0), *mid = rowBody(1), *hi = rowBody(2);
    const std::size_t n = m.body.tris.size();
    if (n == 0 || n % 3 || lo == hi || lo->tris.size() != n || mid->tris.size() != n || hi->tris.size() != n) return;
    for (std::size_t i = 0; i < n; ++i)
        for (const formats::MeshPart* q : {lo, hi})
            if (std::abs(q->tris[i].uv[0] - mid->tris[i].uv[0]) > 1e-4f || std::abs(q->tris[i].uv[1] - mid->tris[i].uv[1]) > 1e-4f)
                return;  // not the same corners
    auto blend = [&](float wpos) {
        formats::MeshPart out;
        out.tris = mid->tris;
        const formats::MeshPart* end = wpos < 0 ? lo : hi;
        const float t = std::abs(wpos);
        for (std::size_t i = 0; i < n; ++i) {
            formats::MeshVertex& v = out.tris[i];
            const formats::MeshVertex &a = mid->tris[i], &b = end->tris[i];
            float len = 0;
            for (int c = 0; c < 3; ++c) {
                v.pos[c] = a.pos[c] + (b.pos[c] - a.pos[c]) * t;
                v.nrm[c] = a.nrm[c] + (b.nrm[c] - a.nrm[c]) * t;
                len += v.nrm[c] * v.nrm[c];
            }
            if (len > 1e-12f)
                for (float& c : v.nrm) c /= std::sqrt(len);
        }
        return out;
    };
    const int first = int(m.bodyPoses.size());
    for (int k = 0; k < WingBeat::kPhases; ++k) m.bodyPoses.push_back(blend(WingBeat::position(k)));
    // The wing triangles: a corner moves more than 0.5 px between the stroke ends.
    std::vector<char> wing(n / 3, 0);
    std::size_t wingTris = 0;
    for (std::size_t t = 0; t < n / 3; ++t) {
        for (std::size_t c = 0; c < 3 && !wing[t]; ++c) {
            const float* p0 = lo->tris[t * 3 + c].pos;
            const float* p1 = hi->tris[t * 3 + c].pos;
            if (std::hypot(p0[0] - p1[0], p0[1] - p1[1], p0[2] - p1[2]) > 0.5f) wing[t] = 1;
        }
        wingTris += std::size_t(wing[t]);
    }
    for (const formats::MeshPart* end : {lo, hi}) {
        formats::MeshPart g;
        g.tris.reserve(wingTris * 3);
        for (std::size_t t = 0; t < n / 3; ++t)
            if (wing[t]) g.tris.insert(g.tris.end(), end->tris.begin() + std::ptrdiff_t(t * 3), end->tris.begin() + std::ptrdiff_t(t * 3 + 3));
        m.bodyPoses.push_back(std::move(g));
    }
    ai.beatFirst = first;
    ai.ghostFirst = first + WingBeat::kPhases;
    SDL_Log("3D models: wing beat: %d blended poses, %zu of %zu triangles are wings", WingBeat::kPhases, wingTris, n / 3);
}

// The pose of a unit's model, chosen from the same state as its 2D frame (MapRenderer::drawUnit):
// infantry: the frame map entry of art frame animFrame * dirs + direction column (the direction-
// less deaths / fidgets: column animType - 9); the harvester docking / unloading at a refinery
// (animFrame != 0): pose animFrame (its EX_HARV frame); a unit whose art has animation rows (the
// ornithopter's wing beat, World::flyUnit = FlyUnit 0x494fd0: rows 0-1-2 every 5 ticks, row 2
// held, back): the pose of row animFrame (2D frame = first + animFrame * dirs + direction,
// re/notes/rendering.md §2).
ModelRenderer::UnitPose ModelRenderer::unitPose(const game::Unit& u, int type, int mi) const {
    UnitPose p;
    if (mi < 0 || std::size_t(mi) >= anim_.size() || type < 0 || type >= formats::kMaxUnitTypes) return p;
    const AnimInfo& ai = anim_[std::size_t(mi)];
    const auto& tmpl = t_.bin.units[type];
    if (!ai.frameMap.frames.empty() && tmpl.unitArt >= 0 && tmpl.unitArt < formats::kMaxUnitArt) {
        const int dirs = std::max(1, int(t_.bin.unitArtDirectionFrames[tmpl.unitArt]));
        int dir = tmpl.directionFrames[u.facing & 31];
        if (u.animType > 8) dir = u.animType - 9;
        const int key = u.animFrame * dirs + dir;
        if (key >= 0 && std::size_t(key) < ai.frameMap.frames.size() && !ai.frameMap.frames[std::size_t(key)].anim.empty()) {
            const FrameMapEntry& e = ai.frameMap.frames[std::size_t(key)];
            p.framed = true;
            p.anim = ai.frameAnim[std::size_t(key)];
            float frame = e.frame;
            if (smoothAnim_) {  // towards the next original frame of the same strip (3 ticks per frame)
                const int next = (u.animFrame + 1) * dirs + dir;
                if (std::size_t(next) < ai.frameMap.frames.size() && ai.frameMap.frames[std::size_t(next)].anim == e.anim &&
                    ai.frameMap.frames[std::size_t(next)].frame == e.frame + 1) {
                    // The tick phase too (the frame counter only steps per tick); in 1/8 frames, so the cached poses
                    // (paletteFor) stay few.
                    const float k = std::min(1.0f, (float(std::min<int>(u.animDelay, 2)) + tickPhase_) / 3.0f);
                    frame += std::round(k * 8.0f) / 8.0f;
                }
            }
            p.time = frame / kPoseFps;
            p.yaw = e.yaw;
            p.shiftE = e.shiftE;
            p.shiftN = e.shiftN;
            p.scale = e.scale;
            p.alpha = e.alpha;
        }
        return p;
    }
    auto pose = [&](int k) {
        if (k < 0 || k >= ai.poseCount) return;
        if (ai.poseAnim >= 0) {
            p.anim = ai.poseAnim;
            p.time = float(k) / kPoseFps;
        }
        const formats::Model3D& m = models_[std::size_t(mi)];
        if (std::size_t(k) < m.bodyPoses.size() && !m.bodyPoses[std::size_t(k)].empty()) p.bodyPose = k;
    };
    if (tmpl.specialBehavior == 1) {
        if (u.animFrame != 0) pose(u.animFrame);
    } else if (ai.rows) {
        const int row = u.animFrame;
        pose(ai.rowPoses.empty() ? row : (std::size_t(row) < ai.rowPoses.size() ? ai.rowPoses[std::size_t(row)] : -1));
    }
    return p;
}

// Infantry (frame-map poses): the drawn yaw eases towards the frame's (the 8 direction columns turned a soldier
// 45 degrees in one tick), quickly (tau 45 ms: a turn still reads as one) and the short way round. A unit new
// to its slot, or not drawn for a while, starts at the frame's yaw.
// Flyers (carryalls, ornithopters, frigates and a carried unit): the original turns them one of 32 facing slots
// per tick, which in 3D snapped the hull 11.25 degrees at a time; their drawn facing (in slots) eases the same
// way (tau 90 ms), keyed by the flyer itself so a carryall and its cargo turn together.
void ModelRenderer::easeInfantryYaw(const ModelFrame& f, const game::Unit& u, int type, int mi) {
    const UnitPose p = unitPose(u, type, mi);
    const std::uint32_t key = std::uint32_t(u.side) << 16 | std::uint32_t(u.index);
    if (!p.framed && (u.flags & 0x140) && smoothAnim_) {
        if (infantryYaw_.size() > 4096) infantryYaw_.clear();
        InfantryYaw& y = infantryYaw_[key];
        const float target = float(u.facing & 31);
        // (Flyer motion: on its render clock, every drawn frame - the game clock f.time only steps per tick, so the
        // eased turn moved in tick-sized jumps; a banked turn shows them.)
        const double now = flyerMotion() ? flyClock_ : f.time;
        const double dt = now - y.time;
        if (y.type != -2 - int(u.type) || dt < 0 || dt > 0.5) {
            y.yaw = target;
        } else if (dt > 0) {
            float d = std::fmod(target - y.yaw, 32.0f);
            if (d > 16) d -= 32;
            if (d < -16) d += 32;
            y.yaw += d * float(1.0 - std::exp(-dt / 0.09));
            if (std::abs(d) < 0.01f) y.yaw = target;
            y.yaw = std::fmod(y.yaw + 32.0f, 32.0f);
        }
        y.time = now;
        y.type = -2 - int(u.type);  // (flyer entries: never equal to an infantry entry's model type)
        return;
    }
    if (!p.framed || !smoothAnim_) {
        if (!infantryYaw_.empty()) infantryYaw_.erase(key);
        return;
    }
    if (infantryYaw_.size() > 4096) infantryYaw_.clear();
    InfantryYaw& y = infantryYaw_[key];
    const double dt = f.time - y.time;
    if (y.type != type || dt < 0 || dt > 0.5) {
        y.yaw = p.yaw;
    } else {
        float d = std::fmod(p.yaw - y.yaw, 360.0f);
        if (d > 180) d -= 360;
        if (d < -180) d += 360;
        y.yaw += d * float(1.0 - std::exp(-dt / 0.045));
        if (std::abs(p.yaw - y.yaw) < 0.05f) y.yaw = p.yaw;
    }
    y.time = f.time;
    y.type = type;
}

// The pose of a building's model: the overlay frame its 2D drawing would show (MapRenderer::
// drawBuilding: flags HAS_ANIMATION + permanent / once, not damaged, not building up; frame =
// animCounter / animationSpeed) or a silo's fill level, through the pose spec (default frame - 1).
int ModelRenderer::buildingPose(const game::World& w, const game::Building& b, int mi) const {
    if (mi < 0 || std::size_t(mi) >= anim_.size()) return -1;
    const AnimInfo& ai = anim_[std::size_t(mi)];
    if (ai.poseCount <= 0 || (b.flags & 0x6)) return -1;
    const auto& t = t_.bin.buildings[b.type];
    auto pick = [&](const std::vector<int>& map, int k) {
        const int p = map.empty() ? k - 1 : (k >= 0 && std::size_t(k) < map.size() ? map[std::size_t(k)] : -1);
        return p >= 0 && p < ai.poseCount ? p : -1;
    };
    if ((b.flags & 0x30) && (b.flags & 0x40) && b.health * 2 >= std::int32_t(t.hitPoints)) {
        const int a = t.buildingAnimation;
        if (a >= 0 && a < formats::kMaxBuildingTypes) {
            const int k = b.animCounter / std::max(1, int(t_.bin.buildings[a].animationSpeed));
            if (k < t_.bin.buildingAnimationFrames[a]) return pick(ai.animFrames, k);
        }
        return -1;
    }
    if (t.specialBehavior == 14 || t.specialBehavior == 16) {
        // Walls and wall-linking turrets: the wall-link frame of MapRenderer::drawBuilding (the walls / linking
        // turrets on the four neighbouring cells), through the spec's "levels" (frame -> pose; the wall model
        // tools/models/wall.py: the arms shown, the turrets' wall stubs).
        auto links = [&](int x, int y) {
            if (!w.inBounds(x, y)) return false;
            const auto& c = w.cell(x, y);
            if (c.buildingSide < 0) return false;
            const auto& o = w.sides()[std::size_t(c.buildingSide)].buildings[std::size_t(c.buildingIndex)];
            if (o.tileX != x || o.tileY != y || o.type < 0 || o.type >= formats::kMaxBuildingTypes) return false;
            const int sb = t_.bin.buildings[o.type].specialBehavior;
            return sb == 14 || sb == 16;
        };
        static constexpr int kWallFrameMapping[16] = {0, 2, 3, 12, 1, 6, 11, 7, 4, 13, 5, 9, 15, 10, 8, 14};
        const int m = (links(b.tileX - 1, b.tileY) ? 1 : 0) | (links(b.tileX, b.tileY - 1) ? 2 : 0) |
                      (links(b.tileX + 1, b.tileY) ? 4 : 0) | (links(b.tileX, b.tileY + 1) ? 8 : 0);
        return ai.levels.empty() ? -1 : pick(ai.levels, kWallFrameMapping[m]);
    }
    if (t.specialBehavior == 5) {  // silo: min(spice * 4500 / capacity / 1500, N - 1), as the 2D main frame
        const auto& sd = w.sides()[std::size_t(b.side)];
        const int n = t.buildingArt >= 0 && t.buildingArt < formats::kMaxBuildingArt ? int(t_.bin.buildingArtDirections[t.buildingArt]) : 1;
        if (sd.maxStorage <= 0) return pick(ai.levels, 0);
        const auto lvl = std::uint64_t(std::uint32_t(sd.spice)) * 4500u / std::uint32_t(sd.maxStorage) / 1500u;
        return pick(ai.levels, int(std::min<std::uint64_t>(lvl, std::uint64_t(std::max(1, n) - 1))));
    }
    return -1;
}

int ModelRenderer::paletteFor(int mi, int anim, float time) {
    const formats::Model3D& m = models_[std::size_t(mi)];
    if (anim < 0 || m.skeleton.empty() || animOff_) return -1;
    const std::uint64_t key = (std::uint64_t(std::uint32_t(mi)) << 40) | (std::uint64_t(std::uint32_t(anim) & 0xFFFFF) << 20) |
                              std::uint64_t(std::uint32_t(std::lround(std::max(0.0f, time) * kPoseFps * 64.0f)) & 0xFFFFF);
    if (const auto it = frameSlots_.find(key); it != frameSlots_.end()) return it->second;
    auto it = poseCache_.find(key);
    if (it == poseCache_.end()) {
        std::vector<float> pal;
        posePalette(m.skeleton, anim, time, pal);
        it = poseCache_.emplace(key, std::move(pal)).first;
    }
    const int base = int(paletteData_.size() / 16);
    paletteData_.insert(paletteData_.end(), it->second.begin(), it->second.end());
    frameSlots_.emplace(key, base);
    return base;
}

// The skeleton wheel nodes of a model and their radii; needs the CPU mesh, so it runs at the upload,
// before MeshPart::slim drops the vertices (docs/memory.md).
void ModelRenderer::buildWheels(int mi) {
    const formats::Model3D& m = models_[std::size_t(mi)];
    if (wheels_.size() < models_.size()) wheels_.resize(models_.size());
    Wheels& wh = wheels_[std::size_t(mi)];
    if (!wh.built && !m.skeleton.empty()) {
        wh.built = true;
        std::vector<float> world;
        restWorld(m.skeleton, world);
        for (std::size_t n = 0; n < m.skeleton.nodes.size() && n < 255; ++n) {
            std::string nm = m.skeleton.nodes[n].name;
            for (char& c : nm) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (nm.rfind("wheel", 0) != 0 && nm.rfind("sprocket", 0) != 0 && nm.rfind("idler", 0) != 0) continue;
            float r[16], ri[16];
            mat4Mul(m.skeleton.place, &world[n * 16], r);
            if (!mat4Inverse(r, ri)) continue;
            // Radius: the farthest vertex bound to the node from its axle (the node's local x axis).
            const float ox = r[12], oy = r[13], oz = r[14];
            float axl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
            if (axl < 1e-6f) continue;
            const float axx = r[0] / axl, axy = r[1] / axl, axz = r[2] / axl;
            float rad = 0;
            for (const auto& v : m.body.tris) {
                if (v.joint[0] != n || v.weight[0] == 0) continue;
                const float dx = v.pos[0] - ox, dy = v.pos[1] - oy, dz = v.pos[2] - oz;
                const float along = dx * axx + dy * axy + dz * axz;
                rad = std::max(rad, std::sqrt(std::max(0.0f, dx * dx + dy * dy + dz * dz - along * along)));
            }
            if (rad < 0.5f) continue;
            // Track marks: a ground wheel's tyre (lateral extent of its vertices, round its axle centre).
            if (std::abs(axx) > 0.9f && nm.find("drum") == std::string::npos) {  // (a harvester's drum: no tyre)
                float x0 = 1e30f, x1 = -1e30f, ground = 1e30f;
                for (const auto& v : m.body.tris) {
                    ground = std::min(ground, v.pos[1]);
                    if (v.joint[0] != n || v.weight[0] == 0) continue;
                    x0 = std::min(x0, v.pos[0]), x1 = std::max(x1, v.pos[0]);
                }
                if (x1 > x0 && oy - rad <= ground + 0.3f * rad + 0.5f) {
                    if (contacts_.size() < models_.size()) contacts_.resize(models_.size());
                    contacts_[std::size_t(mi)].push_back({x0, x1, oz - rad, oz + rad, false});
                }
            }
            wh.node.push_back(int(n));
            wh.rest.insert(wh.rest.end(), r, r + 16);
            wh.restInv.insert(wh.restInv.end(), ri, ri + 16);
            wh.radius.push_back(rad);
        }
        if (!wh.node.empty()) SDL_Log("3D models: %s: %zu skeleton wheels", m.name.c_str(), wh.node.size());
    }
}

int ModelRenderer::wheelPalette(int mi, int anim, float /*time*/, float odometer, float spin) {
    const formats::Model3D& m = models_[std::size_t(mi)];
    if (m.skeleton.empty() || animOff_ || std::size_t(mi) >= wheels_.size()) return -1;
    const Wheels& wh = wheels_[std::size_t(mi)];
    if (wh.node.empty() || anim >= 0) return -1;  // (an animated pose - a docking harvester - keeps its palette)
    const int base = int(paletteData_.size() / 16);
    const std::size_t n = m.skeleton.nodes.size();
    static const float kId[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (std::size_t i = 0; i < n; ++i) paletteData_.insert(paletteData_.end(), kId, kId + 16);
    for (std::size_t w = 0; w < wh.node.size(); ++w) {
        // Forward = the hull's -z (north in the model), the wheel's top moves forward: about +x by -angle.
        // (Turning: a wheel left of the centre line runs forward in a right turn, render3d/model_drive.hpp.)
        const float a = -(odometer - spin * wh.rest[w * 16 + 12]) / wh.radius[w], c = std::cos(a), s = std::sin(a);
        const float rx[16] = {1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0, 0, 0, 0, 1};
        float t0[16], t1[16];
        mat4Mul(&wh.rest[w * 16], rx, t0);
        mat4Mul(t0, &wh.restInv[w * 16], t1);
        std::copy(t1, t1 + 16, paletteData_.begin() + std::ptrdiff_t((std::size_t(base) + std::size_t(wh.node[w])) * 16));
    }
    return base;
}

// This frame's palette -> vertex storage buffer 0 (grown as needed; at least one matrix so the
// binding is always valid).
void ModelRenderer::uploadPalette(SDL_GPUCommandBuffer* cmd) {
    if (paletteData_.empty()) {
        static const float kId[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        paletteData_.assign(kId, kId + 16);
    }
    const std::uint32_t n = std::uint32_t(paletteData_.size() / 16);
    if (n > paletteCap_ || !palette_ || !paletteTb_) {
        if (palette_) SDL_ReleaseGPUBuffer(dev_, palette_);
        if (paletteTb_) SDL_ReleaseGPUTransferBuffer(dev_, paletteTb_);
        paletteCap_ = std::max<std::uint32_t>(256, n + n / 2);
        SDL_GPUBufferCreateInfo bi{};
        bi.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        bi.size = paletteCap_ * 64;
        palette_ = SDL_CreateGPUBuffer(dev_, &bi);
        SDL_GPUTransferBufferCreateInfo ti{};
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        ti.size = paletteCap_ * 64;
        paletteTb_ = SDL_CreateGPUTransferBuffer(dev_, &ti);
        if (!palette_ || !paletteTb_) {
            SDL_Log("3D models: joint palette buffer failed: %s", SDL_GetError());
            paletteCap_ = 0;
            return;
        }
    }
    void* p = SDL_MapGPUTransferBuffer(dev_, paletteTb_, true);
    if (!p) return;
    std::memcpy(p, paletteData_.data(), std::size_t(n) * 64);
    SDL_UnmapGPUTransferBuffer(dev_, paletteTb_);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTransferBufferLocation src{paletteTb_, 0};
    SDL_GPUBufferRegion reg{palette_, 0, n * 64};
    SDL_UploadToGPUBuffer(cp, &src, &reg, true);
    SDL_EndGPUCopyPass(cp);
}

bool ModelRenderer::ensurePipelines(SDL_GPUDevice* dev, const ModelFrame& f) {
    if (pipelineFailed_) return false;
    const bool anyPbr = std::any_of(models_.begin(), models_.end(), [](const formats::Model3D& m) { return m.hasPbrMaps(); });
    if (meshPipe_ && dev == dev_ && f.colorFormat == colorFmt_ && f.depthFormat == depthFmt_ && f.samples == samples_ &&
        f.aniso == aniso_ && pbrBuilt_ == anyPbr)
        return true;
    pbrBuilt_ = anyPbr;
    if (dev_ && dev != dev_) return false;  // one device per app
    dev_ = dev;
    if (meshPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, meshPipe_);
    if (shadowPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, shadowPipe_);
    if (projShadowPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, projShadowPipe_);
    if (depthPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, depthPipe_);
    if (viewDepthPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, viewDepthPipe_);
    if (walkPipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, walkPipe_);
    if (meshOpaquePipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, meshOpaquePipe_);
    for (SDL_GPUGraphicsPipeline* p : {pbrPipe_, pbrOpaquePipe_, pbrWalkPipe_})
        if (p) SDL_ReleaseGPUGraphicsPipeline(dev_, p);
    meshPipe_ = shadowPipe_ = projShadowPipe_ = depthPipe_ = viewDepthPipe_ = walkPipe_ = meshOpaquePipe_ = nullptr;
    pbrPipe_ = pbrOpaquePipe_ = pbrWalkPipe_ = nullptr;
    depthPipeFmt_ = SDL_GPU_TEXTUREFORMAT_INVALID;
    colorFmt_ = f.colorFormat;
    depthFmt_ = f.depthFormat;
    samples_ = f.samples;
    SDL_GPUShader* vs = createShader(dev_, ShaderId::ModelVs, 0, 1, 1);
    SDL_GPUShader* fsM = createShader(dev_, ShaderId::ModelFs, 4, 2, 1);
    SDL_GPUShader* fsS = createShader(dev_, ShaderId::ShadowFs, 3, 1);
    SDL_GPUShader* vsS = createShader(dev_, ShaderId::ModelShadowVs, 0, 1, 1);
    // Reimagined models (PBR maps): only when a loaded model has them (Reimagined off: never created).
    SDL_GPUShader* fsP = anyPbr ? createShader(dev_, ShaderId::ModelPbrFs, 6, 3, 1) : nullptr;
    if (vs && fsM && fsS && vsS) {
        SDL_GPUColorTargetDescription ctd{};
        ctd.format = colorFmt_;
        ctd.blend_state.enable_blend = true;
        ctd.blend_state.color_blend_op = ctd.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        ctd.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ctd.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ctd.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        ctd.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        SDL_GPUGraphicsPipelineCreateInfo pi{};
        pi.vertex_shader = vs;
        pi.fragment_shader = fsM;
        const VertexLayout layout;
        pi.vertex_input_state = layout.state();
        pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        pi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        pi.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        pi.rasterizer_state.enable_depth_clip = gpuDepthClip();
        pi.multisample_state.sample_count = samples_;
        pi.depth_stencil_state.enable_depth_test = true;
        pi.depth_stencil_state.enable_depth_write = true;
        pi.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        pi.target_info.color_target_descriptions = &ctd;
        pi.target_info.num_color_targets = 1;
        pi.target_info.depth_stencil_format = depthFmt_;
        pi.target_info.has_depth_stencil_target = true;
        // Walkable cells (docs/3d-models.md "Walkable cells"): every mesh writes its stencil
        // reference where it is drawn (units on a building's walkable cells: that building's, all
        // else 0); walkPipe_ then draws those buildings' parts over the walkable cells except where
        // their own units are in front.
        // D2K_WALK_OFF=1: off (A/B screenshots).
        static const bool walkOff = [] {
            const char* e = std::getenv("D2K_WALK_OFF");
            return e && e[0] == '1';
        }();
        const bool stencil = !walkOff && (depthFmt_ == SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT ||
                                          depthFmt_ == SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT);
        if (stencil) {
            SDL_GPUStencilOpState st{};
            st.fail_op = st.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
            st.pass_op = SDL_GPU_STENCILOP_REPLACE;
            st.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
            pi.depth_stencil_state.enable_stencil_test = true;
            pi.depth_stencil_state.front_stencil_state = pi.depth_stencil_state.back_stencil_state = st;
            pi.depth_stencil_state.compare_mask = pi.depth_stencil_state.write_mask = 0xFF;
        }
        meshPipe_ = createPipeline(dev_, pi, "models meshPipe");
        auto withPbr = [&](SDL_GPUGraphicsPipeline*& out) {  // the same state with model_pbr_fs
            if (!fsP) return;
            pi.fragment_shader = fsP;
            out = createPipeline(dev_, pi, "models out");
            if (!out) SDL_Log("3D models: PBR pipeline failed: %s", SDL_GetError());
            pi.fragment_shader = fsM;
        };
        withPbr(pbrPipe_);
        {
            SDL_GPUColorTargetDescription opaque = ctd;
            opaque.blend_state = {};
            opaque.blend_state.enable_color_write_mask = true;  // the scene's alpha stays as before (blend: dst alpha kept)
            opaque.blend_state.color_write_mask = SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B;
            pi.target_info.color_target_descriptions = &opaque;
            meshOpaquePipe_ = createPipeline(dev_, pi, "models meshOpaquePipe");
            withPbr(pbrOpaquePipe_);
            pi.target_info.color_target_descriptions = &ctd;
        }
        if (stencil) {
            SDL_GPUStencilOpState st{};
            st.fail_op = st.depth_fail_op = st.pass_op = SDL_GPU_STENCILOP_KEEP;
            st.compare_op = SDL_GPU_COMPAREOP_NOT_EQUAL;
            pi.depth_stencil_state.front_stencil_state = pi.depth_stencil_state.back_stencil_state = st;
            pi.depth_stencil_state.write_mask = 0;
            walkPipe_ = createPipeline(dev_, pi, "models walkPipe");
            if (!walkPipe_) SDL_Log("3D models: walkable-cell pipeline failed: %s", SDL_GetError());
            withPbr(pbrWalkPipe_);
            pi.depth_stencil_state.enable_stencil_test = false;
            pi.depth_stencil_state.compare_mask = pi.depth_stencil_state.write_mask = 0;
        }
        pi.fragment_shader = fsS;
        pi.depth_stencil_state.enable_depth_write = false;
        shadowPipe_ = createPipeline(dev_, pi, "models shadowPipe");
        // Projected shadows: depth-written and LESS, so overlapping shadow triangles (same plane)
        // darken the ground once.
        pi.vertex_shader = vsS;
        pi.depth_stencil_state.enable_depth_write = true;
        pi.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
        projShadowPipe_ = createPipeline(dev_, pi, "models projShadowPipe");
        if (!meshPipe_ || !shadowPipe_ || !projShadowPipe_) SDL_Log("3D models: pipeline failed: %s", SDL_GetError());
        SDL_Log("3D models: walkable cells %s", walkPipe_ ? "on (stencil)" : "off");
    }
    for (SDL_GPUShader* s : {vs, fsM, fsS, vsS, fsP})
        if (s) SDL_ReleaseGPUShader(dev_, s);
    if (linear_ && f.aniso != aniso_) {  // a new anisotropy (Quality): a new sampler
        SDL_ReleaseGPUSampler(dev_, linear_);
        SDL_ReleaseGPUSampler(dev_, nearest_);
        linear_ = nearest_ = nullptr;
    }
    aniso_ = f.aniso;
    if (!nearest_) {
        SDL_GPUSamplerCreateInfo si{};
        si.min_filter = si.mag_filter = SDL_GPU_FILTER_NEAREST;
        si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        nearest_ = SDL_CreateGPUSampler(dev_, &si);
        si.min_filter = si.mag_filter = SDL_GPU_FILTER_LINEAR;
        si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        si.max_lod = 1000.0f;
        si.address_mode_u = si.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        si.enable_anisotropy = gpuAnisotropy() && f.aniso > 1;  // Quality::aniso
        si.max_anisotropy = float(std::max(1, f.aniso));
        linear_ = SDL_CreateGPUSampler(dev_, &si);
    }
    if (!meshPipe_ || !shadowPipe_ || !projShadowPipe_ || !nearest_ || !linear_) {
        pipelineFailed_ = true;
        return false;
    }
    return true;
}

// Uploads the models read since the last upload (the first frame: all of them; later a type that
// appeared, loadPending) as one page: geometry + textures, then keeps only what picking needs on the CPU.
void ModelRenderer::upload(SDL_GPUDevice* dev) {
    if (uploadedModels_ >= models_.size() || !dev || (dev_ && dev != dev_)) return;
    dev_ = dev;
    const std::size_t firstModel = uploadedModels_;
    uploadedModels_ = models_.size();
    render::mem::checkpoint("3D models: upload starts");
    std::vector<float> v;
    std::vector<std::uint32_t> idx;
    // Equal corners (all 20 floats bit for bit) share one vertex (per part).
    auto vertexHash = [&](std::uint32_t i) {
        std::uint64_t h = 1469598103934665603ull;
        const auto* b = reinterpret_cast<const std::uint8_t*>(&v[std::size_t(i) * kVertexFloats]);
        for (int k = 0; k < kVertexFloats * 4; ++k) h = (h ^ b[k]) * 1099511628211ull;
        return std::size_t(h);
    };
    auto vertexEq = [&](std::uint32_t a, std::uint32_t b) {
        return std::memcmp(&v[std::size_t(a) * kVertexFloats], &v[std::size_t(b) * kVertexFloats], kVertexFloats * 4) == 0;
    };
    std::unordered_set<std::uint32_t, decltype(vertexHash), decltype(vertexEq)> seen(0, vertexHash, vertexEq);
    // plan: the model's Assemble parts (buildings; nullptr = none); body: p is the body the plan was
    // made from (its triangles' parts are known), else each triangle goes to the part that holds it.
    // gear: the running gear of the part's corners (vehicles; render3d/model_drive.hpp), in the same
    // vertex attributes (units have no Assemble parts).
    auto put = [&](const formats::MeshPart& p, const AssemblyPlan* plan = nullptr, bool body = false,
                   const std::vector<DriveAttr>* gear = nullptr) {
        Range r{std::uint32_t(idx.size()), std::uint32_t(p.tris.size())};
        seen.clear();
        seen.reserve(p.tris.size());
        float pa[4] = {};
        std::uint8_t pb[4] = {};
        for (std::size_t vi = 0; vi < p.tris.size(); ++vi) {
            const auto& x = p.tris[vi];
            if (plan && !plan->empty() && vi % 3 == 0) {
                int part = -1;
                if (body && vi / 3 < plan->bodyTris.size()) part = plan->bodyTris[vi / 3];
                else if (vi + 2 < p.tris.size()) {
                    float c[3];
                    for (int k = 0; k < 3; ++k) c[k] = (x.pos[k] + p.tris[vi + 1].pos[k] + p.tris[vi + 2].pos[k]) / 3.0f;
                    part = assemblyPartAt(*plan, c);
                }
                if (part >= 0) assemblyVertexAttrs(plan->parts[std::size_t(part)], pa, pb);
            }
            if (gear && vi < gear->size()) {
                std::copy((*gear)[vi].a, (*gear)[vi].a + 4, pa);
                std::copy((*gear)[vi].b, (*gear)[vi].b + 4, pb);
            }
            float f16[kVertexFloats] = {x.pos[0], x.pos[1], x.pos[2], x.nrm[0], x.nrm[1], x.nrm[2], x.uv[0], x.uv[1],
                                        x.rgba[0], x.rgba[1], x.rgba[2], x.rgba[3], x.house, x.lit, x.textured, x.oneSided,
                                        x.gloss, x.metal, 0, 0, pa[0], pa[1], pa[2], pa[3], 0};
            std::memcpy(&f16[18], x.joint, 4);   // UBYTE4_NORM joints
            std::memcpy(&f16[19], x.weight, 4);  // UBYTE4_NORM weights
            std::memcpy(&f16[24], pb, 4);        // UBYTE4_NORM Assemble timing / motion / direction
            const std::uint32_t at = std::uint32_t(v.size() / kVertexFloats);
            v.insert(v.end(), f16, f16 + kVertexFloats);
            const auto [it, added] = seen.insert(at);
            if (!added) v.resize(v.size() - kVertexFloats);  // an equal corner is there already
            idx.push_back(*it);
        }
        return r;
    };
    // Textures: GPU-ready ones (glTF packs: Model3D::colorTex / pbrTex / nrmTex with their mip chains,
    // render3d/model_texture.*) as they are; raw RGBA8 ones (PS1 models, white) get their mip chain
    // generated on the GPU after the upload: a unit is a few dozen pixels across while its texture is
    // 1-2k - without mips every pixel read far-apart texels (cache misses: the model pass cost most
    // of a frame with a few dozen tanks in view, and the textures shimmered).
    struct TexUp {
        SDL_GPUTexture* tex = nullptr;
        const std::vector<std::uint32_t>* px = nullptr;  // raw RGBA8 (level 0)
        int w = 0, h = 0;
        PreparedTexture* prep = nullptr;  // or every level of this
        bool mips = false;                // generate the mip chain on the GPU
    };
    std::vector<TexUp> texUps;
    auto makeTex = [&](int w, int h) {
        SDL_GPUTextureCreateInfo ci{};
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = Uint32(w);
        ci.height = Uint32(h);
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        if (w > 1 || h > 1) {
            for (int m = std::max(w, h); m > 1; m >>= 1) ++ci.num_levels;
            ci.usage |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;  // SDL_GenerateMipmapsForGPUTexture blits into the levels
        }
        SDL_GPUTexture* t = SDL_CreateGPUTexture(dev_, &ci);
        if (t) gpuTexBytes_ += render::mem::textureBytes(w, h, 4.0, int(ci.num_levels));
        return t;
    };
    auto addRaw = [&](const std::vector<std::uint32_t>& px, int w, int h) -> SDL_GPUTexture* {
        SDL_GPUTexture* t = makeTex(w, h);
        if (t) texUps.push_back({t, &px, w, h, nullptr, w > 1 || h > 1});
        return t;
    };
    auto addPrepared = [&](PreparedTexture& p) -> SDL_GPUTexture* {
        if (p.empty()) return nullptr;
        SDL_GPUTextureCreateInfo ci{};
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = p.format == TexFormat::BC1   ? SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM
                    : p.format == TexFormat::BC3 ? SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM
                    : p.format == TexFormat::BC5 ? SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM
                                                 : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = Uint32(p.w);
        ci.height = Uint32(p.h);
        ci.layer_count_or_depth = 1;
        ci.num_levels = Uint32(p.levels);
        SDL_GPUTexture* t = SDL_CreateGPUTexture(dev_, &ci);
        if (!t) {
            SDL_Log("3D models: texture %dx%d failed: %s", p.w, p.h, SDL_GetError());
            return nullptr;
        }
        gpuTexBytes_ += std::int64_t(p.bytes());
        texUps.push_back({t, nullptr, p.w, p.h, &p, false});
        return t;
    };
    static const std::vector<std::uint32_t> kWhite{0xFFFFFFFFu};
    if (!white_) white_ = addRaw(kWhite, 1, 1);
    // Assemble build-up (render/building_assemble.hpp): the parts of every building model.
    assembly_.resize(models_.size());
    for (const int mi : buildingModel_)
        if (mi >= int(firstModel) && std::size_t(mi) < models_.size() && assembly_[std::size_t(mi)].empty())
            assembly_[std::size_t(mi)] = planAssembly(models_[std::size_t(mi)]);
    {
        int plans = 0, parts = 0;
        for (std::size_t k = firstModel; k < assembly_.size(); ++k)
            if (!assembly_[k].empty()) ++plans, parts += int(assembly_[k].parts.size());
        if (plans) SDL_Log("3D models: Assemble parts for %d building models (%.1f parts each)", plans, double(parts) / plans);
    }
    // Running gear (render3d/model_drive.hpp): the wheels and track links of the unit models.
    std::vector<char> isUnit(models_.size(), 0);
    for (const int mi : unitModel_)
        if (mi >= int(firstModel) && std::size_t(mi) < models_.size()) isUnit[std::size_t(mi)] = 1;
    for (std::size_t mi = firstModel; mi < models_.size(); ++mi) {
        auto& m = models_[mi];
        const AssemblyPlan* plan = assembly_[mi].empty() ? nullptr : &assembly_[mi];
        DriveGear gear, lodGear;
        static const bool gearOff = std::getenv("D2K_GEAR_OFF") != nullptr;  // A/B checks: no running gear
        if (isUnit[mi] && !plan && !gearOff) {
            std::vector<std::uint8_t> skip(m.skeleton.nodes.size(), 0);  // skeleton wheel nodes turn themselves
            for (std::size_t k = 0; k < skip.size(); ++k) {
                std::string nm = m.skeleton.nodes[k].name;
                for (char& c : nm) c = char(std::tolower(static_cast<unsigned char>(c)));
                skip[k] = nm.rfind("wheel", 0) == 0 || nm.rfind("sprocket", 0) == 0 || nm.rfind("idler", 0) == 0;
            }
            gear = planDriveGear({&m.body, &m.house}, skip);
            if (!m.lodBody.empty()) lodGear = planDriveGear({&m.lodBody, &m.lodHouse}, skip);
            if (contacts_.size() < models_.size()) contacts_.resize(models_.size());
            contacts_[mi] = !gear.contacts.empty() ? gear.contacts : lodGear.contacts;
            if (!gear.empty() || !lodGear.empty()) {
                const std::string lod = m.lodBody.empty() ? std::string()
                                                          : ", simplified " + std::to_string(lodGear.wheels) + " / " +
                                                                std::to_string(lodGear.loops) + " (" + std::to_string(lodGear.links) + ")";
                SDL_Log("3D models: %s running gear: %d wheels, %d track loops (%d links)%s", m.name.c_str(), gear.wheels, gear.loops,
                        gear.links, lod.c_str());
            }
        }
        auto gearOf = [](const DriveGear& dg, std::size_t k) {
            return k < dg.parts.size() && !dg.parts[k].empty() ? &dg.parts[k] : nullptr;
        };
        GpuModel g;
        g.anchor = m.anchor;
        g.body = put(m.body, plan, true, gearOf(gear, 0));
        g.turret = put(m.turret, plan);
        g.shadow = put(m.shadow);
        g.house = put(m.house, plan, false, gearOf(gear, 1));
        for (const auto& bp : m.bodyPoses) g.bodyPoses.push_back(put(bp, plan));
        std::memcpy(g.pivot, m.turretPivot, sizeof g.pivot);
        g.point = m.pointSample;
        g.houseOnTurret = m.houseOnTurret;
        g.projectShadow = m.shadow.empty();
        g.emissive = m.emissiveInAlpha;
        bool anyVertex = false;
        for (const formats::MeshPart* part : {&m.body, &m.turret, &m.house})
            for (const auto& vx : part->tris) {
                g.top = std::max(g.top, vx.pos[1]);
                g.bottom = anyVertex ? std::min(g.bottom, vx.pos[1]) : vx.pos[1];
                anyVertex = true;
            }
        if (isUnit[mi] && anyVertex) buildProfile(g, {&m.body, &m.turret, &m.house});
        if (!m.colorTex.empty()) g.tex = addPrepared(m.colorTex);
        else if (!m.texture.empty() && m.texW > 0 && m.texH > 0) g.tex = addRaw(m.texture, m.texW, m.texH);
        // Reimagined models: the PBR maps (model_pbr_fs) and the simplified version.
        if (m.hasPbrMaps() && g.tex) {
            if (!m.pbrTex.empty()) {
                g.pbrTex = addPrepared(m.pbrTex);
                g.nrmTex = addPrepared(m.nrmTex);
            } else {
                g.pbrTex = addRaw(m.pbrTexture, m.pbrW, m.pbrH);
                g.nrmTex = addRaw(m.normalTexture, m.nrmW, m.nrmH);
            }
        }
        if (!m.lodBody.empty()) {
            g.lodBody = put(m.lodBody, plan, false, gearOf(lodGear, 0));
            g.lodTurret = put(m.lodTurret, plan);
            g.lodHouse = put(m.lodHouse, plan, false, gearOf(lodGear, 1));
            g.hasLod = true;
        }
        gpu_.push_back(g);
    }
    for (std::size_t k = firstModel; k < assembly_.size(); ++k)
        std::vector<std::uint16_t>().swap(assembly_[k].bodyTris);  // only the parts stay (Effects)
    seen.clear();
    seen.rehash(0);
    const Uint32 vbytes = Uint32(v.size() * 4), ibytes = Uint32(idx.size() * 4);
    SDL_GPUBuffer* vb_ = nullptr;
    SDL_GPUBuffer* ib_ = nullptr;
    if (vbytes > 0 && ibytes > 0) {
        SDL_GPUBufferCreateInfo bi{};
        bi.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        bi.size = vbytes;
        vb_ = SDL_CreateGPUBuffer(dev_, &bi);
        bi.usage = SDL_GPU_BUFFERUSAGE_INDEX;
        bi.size = ibytes;
        ib_ = SDL_CreateGPUBuffer(dev_, &bi);
        if (!ib_ && vb_) {
            SDL_ReleaseGPUBuffer(dev_, vb_);
            vb_ = nullptr;
        }
        SDL_Log("3D models: %zu triangles, %zu vertices after sharing equal corners (%.1f MB)", idx.size() / 3,
                v.size() / kVertexFloats, double(vbytes + ibytes) / 1048576.0);
    }
    // Staged in transfer buffers of at most kChunk bytes (a bigger piece gets its own): the whole pack
    // in one (~1.3 GB for opend2k-redesign) exceeds Direct3D 12's resource size limit on cards with less
    // VRAM. Every batch goes in its own command buffer that is waited for before the next one: the
    // staging memory stays at one chunk (all of it alive until the frame's command buffer completed used
    // to double the pack's memory at mission start) and each model's CPU texture copy is freed as soon
    // as it is on the GPU (docs/memory.md). Offsets 512-aligned (D3D12 placement alignment).
    constexpr Uint32 kChunk = 64u << 20;
    struct Up {
        const std::uint8_t* data;
        Uint32 size;
        Uint32 vbOff;      // buffer: offset in it
        const TexUp* tex;  // texture: this level of it
        int level;
        SDL_GPUBuffer* buf;
    };
    std::vector<Up> ups;
    if (vb_) {
        const auto* vp = reinterpret_cast<const std::uint8_t*>(v.data());
        for (Uint32 o = 0; o < vbytes; o += kChunk) ups.push_back({vp + o, std::min(kChunk, vbytes - o), o, nullptr, 0, vb_});
        const auto* ip = reinterpret_cast<const std::uint8_t*>(idx.data());
        for (Uint32 o = 0; o < ibytes; o += kChunk) ups.push_back({ip + o, std::min(kChunk, ibytes - o), o, nullptr, 0, ib_});
        for (const auto& t : texUps) {
            if (t.prep) {
                for (int l = 0; l < t.prep->levels; ++l)
                    ups.push_back({t.prep->data.data() + t.prep->levelOffset(l), Uint32(t.prep->levelBytes(l)), 0, &t, l, nullptr});
            } else {
                ups.push_back({reinterpret_cast<const std::uint8_t*>(t.px->data()), Uint32(t.w * t.h * 4), 0, &t, 0, nullptr});
            }
        }
    }
    auto align = [](Uint32 x) { return (x + 511u) & ~511u; };
    SDL_GPUTransferBuffer* tb = nullptr;
    Uint32 tbSize = 0;
    for (std::size_t i = 0; i < ups.size();) {
        std::size_t j = i;
        Uint32 size = 0;
        while (j < ups.size() && (j == i || align(size) + ups[j].size <= kChunk)) size = align(size) + ups[j++].size;
        if (!tb || tbSize < size) {
            if (tb) SDL_ReleaseGPUTransferBuffer(dev_, tb);
            tbSize = std::max(size, kChunk);
            SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, tbSize, 0};
            tb = SDL_CreateGPUTransferBuffer(dev_, &ti);
        }
        SDL_GPUCommandBuffer* ucmd = tb ? gpuAcquire(dev_, "3D models upload") : nullptr;
        auto* p = ucmd ? static_cast<std::uint8_t*>(SDL_MapGPUTransferBuffer(dev_, tb, false)) : nullptr;
        if (p) {
            Uint32 off = 0;
            for (std::size_t k = i; k < j; off += ups[k++].size) {
                off = align(off);
                std::memcpy(p + off, ups[k].data, ups[k].size);
            }
            SDL_UnmapGPUTransferBuffer(dev_, tb);
            SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(ucmd);
            off = 0;
            for (std::size_t k = i; k < j; off += ups[k++].size) {
                off = align(off);
                if (const TexUp* t = ups[k].tex) {
                    const int l = ups[k].level;
                    SDL_GPUTextureTransferInfo tsrc{tb, off, 0, 0};  // tightly packed
                    SDL_GPUTextureRegion treg{};
                    treg.texture = t->tex;
                    treg.mip_level = Uint32(l);
                    treg.w = Uint32(t->prep ? t->prep->levelW(l) : t->w);
                    treg.h = Uint32(t->prep ? t->prep->levelH(l) : t->h);
                    treg.d = 1;
                    SDL_UploadToGPUTexture(cp, &tsrc, &treg, false);
                } else {
                    SDL_GPUTransferBufferLocation src{tb, off};
                    SDL_GPUBufferRegion reg{ups[k].buf, ups[k].vbOff, ups[k].size};
                    SDL_UploadToGPUBuffer(cp, &src, &reg, false);
                }
            }
            SDL_EndGPUCopyPass(cp);
            for (std::size_t k = i; k < j; ++k)
                if (const TexUp* t = ups[k].tex; t && t->mips && ups[k].level == 0) SDL_GenerateMipmapsForGPUTexture(ucmd, t->tex);
            // Waited for: the transfer buffer is reused and the CPU copies are freed below.
            if (SDL_GPUFence* fence = gpuSubmitWithFence(ucmd, "3D models upload")) {
                SDL_WaitForGPUFences(dev_, true, &fence, 1);
                SDL_ReleaseGPUFence(dev_, fence);
            }
        } else {
            if (ucmd) SDL_CancelGPUCommandBuffer(ucmd);
            SDL_Log("3D models: upload buffer of %u bytes failed: %s", size, SDL_GetError());
        }
        // The CPU copies of the textures whose last level went in this batch.
        for (std::size_t k = i; k < j; ++k)
            if (const TexUp* t = ups[k].tex; t && t->prep && ups[k].level == t->prep->levels - 1)
                std::vector<std::uint8_t>().swap(t->prep->data);
        i = j;
    }
    if (tb) SDL_ReleaseGPUTransferBuffer(dev_, tb);
    std::vector<float>().swap(v);
    std::vector<std::uint32_t>().swap(idx);
    // What stays on the CPU: positions for picking / roofs (MeshPart::slim); nothing of the parts only
    // the GPU draws (shadow polygons, pose meshes, simplified versions); no textures.
    for (std::size_t mi = firstModel; mi < models_.size(); ++mi) {
        auto& m = models_[mi];
        buildWheels(int(mi));  // (reads the body's vertices)
        buildLife(int(mi));    // (too)
        for (formats::MeshPart* part : {&m.body, &m.turret, &m.house}) part->slim();
        for (formats::MeshPart* part : {&m.shadow, &m.lodBody, &m.lodTurret, &m.lodHouse}) part->release();
        for (auto& bp : m.bodyPoses) bp.release();
        for (auto* t : {&m.texture, &m.pbrTexture, &m.normalTexture}) std::vector<std::uint32_t>().swap(*t);
        for (auto* t : {&m.colorTex, &m.pbrTex, &m.nrmTex}) std::vector<std::uint8_t>().swap(t->data);
    }
    if (vb_) {
        gpuBufBytes_ += std::int64_t(vbytes) + std::int64_t(ibytes);
        pages_.push_back({vb_, ib_});
    }
    for (std::size_t mi = firstModel; mi < gpu_.size(); ++mi) gpu_[mi].vb = vb_, gpu_[mi].ib = ib_;
    account();
    render::mem::releaseFreeMemory();  // the full vertices and the staging copies
    render::mem::checkpoint("3D models uploaded");
}

void ModelRenderer::prepare(SDL_GPUDevice* dev, SDL_GPUCommandBuffer* cmd, const ModelFrame& f) {
    draws_.clear();
    if (!active() || !ensurePipelines(dev, f)) return;
    // Types that appeared since (pending, docs/memory.md): read now, uploaded below as a page of their own.
    if (f.world) loadPending(*f.world);
    upload(dev);
    if (pages_.empty()) return;
    paletteData_.clear();
    frameSlots_.clear();
    const Uint64 t0 = SDL_GetTicksNS();
    const std::size_t cached = poseCache_.size();
    collect(f);
    uploadPalette(cmd);
    // D2K_ANIM_STATS=1: animation cost, logged every 120 frames (docs/3d-models.md "Animation").
    static const bool stats = [] {
        const char* e = std::getenv("D2K_ANIM_STATS");
        return e && e[0] == '1';
    }();
    if (stats) {
        static double ns = 0;
        static long frames = 0, posed = 0, drawsN = 0, mats = 0, misses = 0;
        ns += double(SDL_GetTicksNS() - t0);
        ++frames;
        drawsN += long(draws_.size());
        for (const Draw& d : draws_) posed += d.palette >= 0 || d.bodyPose >= 0;
        mats += long(paletteData_.size() / 16);
        misses += long(poseCache_.size() - cached);
        if (frames == 120) {
            SDL_Log("3D models: %.1f models drawn, %.1f posed, %.1f palette matrices (%.1f KB) per frame; %zu poses cached "
                    "(%.2f new per frame); collect + palette %.3f ms per frame",
                    double(drawsN) / 120, double(posed) / 120, double(mats) / 120, double(mats) / 120 * 64 / 1024, poseCache_.size(),
                    double(misses) / 120, ns / 120 / 1e6);
            ns = 0;
            frames = posed = drawsN = mats = misses = 0;
        }
    }
}

void ModelRenderer::drawnFacing(const game::Unit& u, int type, float& body, float& turret) const {
    const bool barrel = type >= 0 && type < formats::kMaxUnitTypes && t_.bin.units[type].barrelArt >= 0;
    body = float(u.facing & 31);
    turret = float((barrel ? u.facingTurret : u.facing) & 31);
    // (A carryall's cargo is drawn with the carrier's slot: only the unit's own type is eased.)
    if (const render::SmoothDrive::Out* d = drive_ && type == u.type ? drive_->out(u.side, u.index) : nullptr) {
        body = d->facing;  // Smooth driving: the drawn path's facings (also with Classic effects)
        turret = barrel ? d->turret : d->facing;
    } else if (const render::Effects::UnitVisual* v = fx_ && type == u.type ? fx_->unitVisual(u.side, u.index) : nullptr) {
        body = v->facing;
        turret = barrel ? v->turret : v->facing;
    }
}

bool ModelRenderer::unitPlacement(const Terrain& terr, const game::World& w, const game::Unit& u, int type, float height,
                                  bool flying, Mat4& body, Mat4& turret, Mat4& tilt, Vec3& at) const {
    if (type < 0 || type >= int(unitModel_.size()) || spriteInfantry(type)) return false;
    const int mi = unitModel_[std::size_t(type)];
    if (mi < 0 || mi >= int(models_.size())) return false;
    // Sub-pixel (the tick interpolation's positions, render/motion.hpp): whole pixels made a soldier walking
    // 1 px per tick step at the tick rate (20 Hz at GameSpeed 75) instead of gliding.
    float gx = float(u.posX) / 65536.0f, gy = float(u.posY) / 65536.0f;
    // On a building's deck (a refinery's dock pad, a repair pad): on top of it, not inside it. A
    // docking harvester backs onto the refinery's inlet (dockOffset); the deck stays its dock cell's.
    const int cellX = int(std::floor(gx / 32)), cellY = int(std::floor(gy / 32));
    // The Death Hand (render/death_hand_flight.hpp): its 2D path drawn as a climb out of the silo, nose up, and a
    // dive onto the target, nose down.
    if (render::DeathHandLeg leg; flying && type == u.type && render::deathHandLeg(w, u, leg)) {
        float h = 0;
        render::deathHandPoint(leg, gx, gy, height, gx, gy, h);
        at = Vec3{gx, flightGround(terr, gx, gy, height) + h, gy};
        tilt = Mat4{};
        body = translate(at.x, at.y, at.z) * yawM(facingAngle(leg.climb ? 0 : 16)) * pitchM(render::deathHandPitch(leg));
        turret = body;
        return true;
    }
    if (float ox, oz; !flying && dockOffset(w, u, mi, gx, gy, ox, oz)) gx += ox, gy += oz;
    // Flyers: above the flight ground (render3d/flight.hpp: clear of nearby cliffs, no jumps at their edges).
    const float ground = !flying                         ? terr.height(gx, gy) + (!active() ? 0.0f : deckAt(w, gx, gy, cellX, cellY))
                         : (u.flags & 0x40) && type == u.type ? landingGround(terr, w, u, gx, gy)
                                                              : flyerGround(terr, u);
    if (flying) height += flyerHang(w, u, type, height);
    at = Vec3{gx, ground + height, gy};
    // Ground vehicles lean with the terrain slope.
    tilt = Mat4{};
    if (!flying) {
        const float e = 8;
        const Vec3 n = normalize(Vec3{terr.height(gx - e, gy) - terr.height(gx + e, gy), 2 * e,
                                      terr.height(gx, gy - e) - terr.height(gx, gy + e)});
        tilt = tiltTo(n);
    }
    float bodyF = 0, turretF = 0;
    drawnFacing(u, type, bodyF, turretF);
    if (flying && (u.flags & 0x140))  // eased flyer facing (easeInfantryYaw)
        if (const auto it = infantryYaw_.find(std::uint32_t(u.side) << 16 | std::uint32_t(u.index));
            it != infantryYaw_.end() && it->second.type == -2 - int(u.type)) {
            const float d = it->second.yaw - bodyF;
            bodyF += d, turretF += d;
        }
    body = translate(at.x, at.y, at.z) * tilt * yawM(facingAngle(bodyF));
    if (flying) {
        // Carried cargo (a delivery's cargo, drawn with its carrier's slot, or a unit a carryall picked up): hung
        // rigidly under the carrier's drawn body - the same height difference as before, but through the carrier's
        // matrix, so it banks / sways with it (flyer motion) and never slides against it (a picked-up unit's own
        // interpolation slid it across the carryall over the pickup tick). Without flyer motion this is the
        // carrier's translate * yaw: the cargo stays where it was drawn.
        const game::Unit* carrier = type != u.type ? &u : ((u.flags & 0x140) == 0x100 ? carrierOf(w, u) : nullptr);
        Mat4 cb, ct, ctilt;
        Vec3 cat;
        if (carrier && unitPlacement(terr, w, *carrier, carrier->type, flyerAltitude(*carrier), true, cb, ct, ctilt, cat)) {
            // (heights above each one's flight ground, hang included: the same ground for both but at the pickup)
            float lx = 0, ly = 0;
            const float d = height - (cat.y - landingGround(terr, w, *carrier, lx, ly));
            float cbF = 0, ctF = 0;
            drawnFacing(*carrier, carrier->type, cbF, ctF);
            if (const auto it = infantryYaw_.find(std::uint32_t(carrier->side) << 16 | std::uint32_t(carrier->index));
                it != infantryYaw_.end() && it->second.type == -2 - int(carrier->type))
                cbF = it->second.yaw;
            body = cb * translate(0, d, 0);
            turretF += cbF - bodyF;  // (facing as its carrier: dragCargo copies it; the turret keeps its offset)
            bodyF = cbF;
            at = Vec3{body.m[12], body.m[13], body.m[14]};
        } else if (const FlyerMotion* fm = type == u.type ? flyerState(u) : nullptr) {
            // Flyer motion (render3d/flyer_motion.hpp): bank / pitch about the model's middle, hover bob / drift.
            const FlyerMotion::Pose p = fm->pose(float(flyClock_));
            const float yaw = facingAngle(bodyF);
            const float rx = std::cos(yaw), rz = std::sin(yaw);  // the right of the heading (facing 0 = north, -z)
            const float pc = std::size_t(mi) < gpu_.size() ? 0.5f * (gpu_[std::size_t(mi)].top + gpu_[std::size_t(mi)].bottom) : 0.0f;
            body = translate(at.x + rx * p.drift, at.y + p.bob, at.z + rz * p.drift) * yawM(yaw) * translate(0, pc, 0) *
                   rollM(p.roll) * pitchM(p.pitch) * translate(0, -pc, 0);
        }
    }
    // Vehicle animation: Modern (render/vehicle_motion.hpp): the hull's pitch / roll about its
    // ground origin, its bounce and its recoil against the last shot; the turret recoils further.
    float turretKick = 0;
    if (const render::VehicleMotion::Pose* vp = vm_ && !flying ? vm_->pose(u.side, u.index) : nullptr) {
        body = translate(at.x - vp->shotX * vp->recoil, at.y + vp->lift + vp->tremble, at.z - vp->shotY * vp->recoil) * tilt *
               yawM(facingAngle(bodyF)) * rollM(vp->roll) * pitchM(vp->pitch);
        turretKick = vp->turretRecoil;
    }
    if (const UnitPose p = unitPose(u, type, mi); p.framed) {
        // A frame-map frame (infantry): its own turn, shift and size, as the 2D frame draws the
        // figure; upright (the original's soldiers do not lean with the ground).
        Mat4 s;
        s.m[0] = s.m[5] = s.m[10] = p.scale;
        // Crushed (CrushInfantry 0x49f8f0: anim 13): the 2D squash frames lie under the vehicle that ran the
        // soldier over (drawn before it). The upright death pose stood inside the hull and poked out through
        // it, so it is flattened onto the ground here (the tank's hull and tracks then cover it).
        if (u.animType == 13) s.m[5] = p.scale * 0.08f;
        tilt = Mat4{};
        float yaw = p.yaw;
        if (const auto it = infantryYaw_.find(std::uint32_t(u.side) << 16 | std::uint32_t(u.index));
            it != infantryYaw_.end() && it->second.type == type)
            yaw = it->second.yaw;
        body = translate(at.x + p.shiftE, at.y, at.z - p.shiftN) * yawM(radians(yaw)) * s;
    }
    // Infantry size (setInfantryScale): the soldier grown about his ground origin (the feet stay on the ground).
    if (infantryScale_ != 1.0f && !flying && type >= 0 && type < formats::kMaxUnitTypes && t_.bin.units[type].isInfantry) {
        Mat4 g;
        g.m[0] = g.m[5] = g.m[10] = infantryScale_;
        body = body * g;
    }
    const formats::Model3D& m = models_[std::size_t(mi)];
    turret = body * translate(m.turretPivot[0], m.turretPivot[1], m.turretPivot[2]) * yawM(facingAngle(turretF - bodyF)) *
             translate(0, 0, turretKick) * translate(-m.turretPivot[0], -m.turretPivot[1], -m.turretPivot[2]);
    return true;
}

// Where a flyer comes down (owner 2026-11-27: the delivered harvester jumped at the release). Its flight ground
// (render3d/flight.hpp), low down blended onto the ground a unit is drawn on there - a building's deck included (a
// free harvester is dropped onto the refinery's dock pad). A delivery carryall over its drop cell is also drawn
// moved onto the cell's centre as it comes down (smoothstep from 40 px to 10 px of altitude; back as it climbs):
// carryallDrop puts the unit there, wherever in the cell the carryall stopped, so its cargo touches down exactly
// where the ground unit is drawn the next frame. gx / gy: the drawn position, moved.
float ModelRenderer::landingGround(const Terrain& terr, const game::World& w, const game::Unit& u, float& gx, float& gy) const {
    gx = float(u.posX) / 65536.0f, gy = float(u.posY) / 65536.0f;
    const float cr = flightSmoother().cruise(terr, u);  // (smoothed cruising ground, render3d/flight.hpp)
    const float alt = flyerAltitude(u);
    const float t = std::clamp((alt - 10.0f) / 30.0f, 0.0f, 1.0f), low = 1 - t * t * (3 - 2 * t);
    if (low <= 0 || !active()) return flightGround(terr, gx, gy, alt, 0, &cr);
    const bool carryall = u.type >= 0 && u.type < int(t_.bin.unitCount) && t_.bin.units[u.type].specialBehavior == game::behaviour::kCarryall;
    if (carryall && (u.flags & 0x800)) {  // a delivery's carryall (kDelivery): over its drop cell
        gx += (float(u.blockToX & 0xff) * 32 + 16 - gx) * low;
        gy += (float(u.blockToY & 0xff) * 32 + 16 - gy) * low;
    }
    const float deck = deckAt(w, gx, gy, int(std::floor(gx / 32)), int(std::floor(gy / 32)));
    return flightGround(terr, gx, gy, alt, deck, &cr);
}

const game::Unit* ModelRenderer::carrierOf(const game::World& w, const game::Unit& u) const {
    if (!(u.flags & 0x100) || (u.flags & 0x40) || u.side < 0 || u.side >= int(w.sides().size())) return nullptr;
    const auto& side = w.sides()[std::size_t(u.side)];
    for (int i = side.firstUnit; i >= 0; i = side.nextObject(i)) {
        const auto& c = side.units[std::size_t(i)];
        if (c.alive && (c.flags & 0x40) && (c.flags & 0x100) && c.enemyIndex == u.index && c.type >= 0 &&
            c.type < int(t_.bin.unitCount) && t_.bin.units[c.type].specialBehavior == game::behaviour::kCarryall)
            return &c;
    }
    return nullptr;
}

const FlyerMotion* ModelRenderer::flyerState(const game::Unit& u) const {
    if (!flyerMotion() || !(u.flags & 0x40)) return nullptr;
    const auto it = flyers_.find(std::uint32_t(u.side) << 16 | std::uint32_t(u.index));
    return it != flyers_.end() && it->second.type == u.type && it->second.frame == flyFrame_ ? &it->second.m : nullptr;
}

// Flyer motion (render3d/flyer_motion.hpp): once per drawn frame, before the draws, every flyer with a model
// (not the Death Hand: its own climb / dive) steps its motion from its drawn position, height and eased facing.
// The render clock advances by the frame time while the game runs (paused: everything holds).
void ModelRenderer::updateFlyers(const ModelFrame& f, const game::World& w) {
    if (!flyerMotion()) {
        flyers_.clear();
        return;
    }
    const float dt = flyRunning_ ? std::clamp(f.frameDt, 0.0f, 0.1f) : 0.0f;
    flyClock_ += double(dt);
    ++flyFrame_;
    auto stepOne = [&](std::size_t si, int ui, const game::Unit& u) {
        if (!u.alive || !(u.flags & 0x40) || (u.flags & 0x200000) || !hasUnitModel(u.type)) return;
        if (render::DeathHandLeg leg; render::deathHandLeg(w, u, leg)) return;
        const int mi = unitModel_[std::size_t(u.type)];
        easeInfantryYaw(f, u, u.type, mi);  // (this frame's eased facing; addUnit's call then changes nothing)
        float bodyF = float(u.facing & 31), turretF = 0;
        drawnFacing(u, u.type, bodyF, turretF);
        if (const auto it = infantryYaw_.find(std::uint32_t(si) << 16 | std::uint32_t(ui));
            it != infantryYaw_.end() && it->second.type == -2 - int(u.type))
            bodyF = it->second.yaw;
        FlyerMotion::Input in;
        in.x = float(u.posX) / 65536.0f;
        in.y = float(u.posY) / 65536.0f;
        in.alt = flyerAltitude(u);
        in.yaw = facingAngle(bodyF);
        in.frigate = t_.bin.units[u.type].specialBehavior == game::behaviour::kFrigate;
        FlyerEntry& e = flyers_[std::uint32_t(si) << 16 | std::uint32_t(ui)];
        if (e.type != u.type || e.frame + 1 != flyFrame_) e.m.reset(in, float(ui % 97) * 0.731f);
        e.type = u.type;
        e.frame = flyFrame_;
        e.m.step(in, dt);
        if (static const bool log = std::getenv("D2K_FLYER_LOG") != nullptr; log) {  // (checks: one line per flyer per frame)
            const FlyerMotion::Pose fp = e.m.pose(float(flyClock_));
            SDL_Log("FLY t=%u #%d type %d spd %.1f acc %.0f yawr %.2f roll %.2f pitch %.2f hover %.2f bob %.2f alt %.0f", w.gameTicks(), ui, int(u.type),
                    e.m.speed, e.m.accel, e.m.yawRate, fp.roll * 57.3f, fp.pitch * 57.3f, e.m.hover, fp.bob, in.alt);
        }
    };
    // Render-only ghost flyers (FlyerGhosts, index 2000+): first handed the motion state of the craft they were (before a
    // new unit in that pool slot takes it over), then stepped like any flyer after the real ones.
    if (f.ghosts) {
        const auto& gu = f.ghosts->units();
        for (std::size_t k = 0; k < gu.size(); ++k) {
            const std::uint32_t nk = std::uint32_t(gu[k].side) << 16 | std::uint32_t(gu[k].index);
            const std::uint32_t ok = std::uint32_t(gu[k].side) << 16 | std::uint32_t(f.ghosts->origIndex(k));
            const auto from = flyers_.find(ok);
            if (flyers_.find(nk) == flyers_.end() && from != flyers_.end() && from->second.type == gu[k].type && from->second.frame + 1 == flyFrame_)
                flyers_[nk] = from->second;
        }
    }
    for (std::size_t si = 0; si < w.sides().size(); ++si) {
        const auto& side = w.sides()[si];
        for (int ui = side.firstUnit; ui >= 0; ui = side.nextObject(ui)) stepOne(si, ui, side.units[std::size_t(ui)]);
    }
    if (f.ghosts)
        for (const game::Unit& g : f.ghosts->units())
            if (g.side >= 0 && g.side < int(w.sides().size())) stepOne(std::size_t(g.side), g.index, g);
    std::erase_if(flyers_, [&](const auto& kv) { return kv.second.frame != flyFrame_; });
}

// Height profile of a unit model (GpuModel::under / over): every triangle rasterized into kProfileRes px columns
// (column centres inside its plan-view projection, plus its corners), keeping the lowest and the highest point.
void ModelRenderer::buildProfile(GpuModel& g, std::initializer_list<const formats::MeshPart*> parts) {
    constexpr float R = GpuModel::kProfileRes;
    float x0 = 1e9f, z0 = 1e9f, x1 = -1e9f, z1 = -1e9f;
    for (const formats::MeshPart* part : parts)
        for (std::size_t k = 0; k < part->corners(); ++k) {
            const float* p = part->pos(k);
            x0 = std::min(x0, p[0]), x1 = std::max(x1, p[0]), z0 = std::min(z0, p[2]), z1 = std::max(z1, p[2]);
        }
    if (x0 > x1 || z0 > z1) return;
    g.profX0 = std::floor(x0 / R) * R, g.profZ0 = std::floor(z0 / R) * R;
    g.profW = int(std::floor((x1 - g.profX0) / R)) + 1, g.profH = int(std::floor((z1 - g.profZ0) / R)) + 1;
    if (g.profW > 512 || g.profH > 512) {  // (not a unit-sized model)
        g.profW = g.profH = 0;
        return;
    }
    const std::size_t n = std::size_t(g.profW) * std::size_t(g.profH);
    g.under.assign(n, std::numeric_limits<float>::infinity());
    g.over.assign(n, -std::numeric_limits<float>::infinity());
    auto put = [&](int ix, int iz, float y) {
        if (ix < 0 || iz < 0 || ix >= g.profW || iz >= g.profH) return;
        const std::size_t i = std::size_t(iz) * std::size_t(g.profW) + std::size_t(ix);
        g.under[i] = std::min(g.under[i], y);
        g.over[i] = std::max(g.over[i], y);
    };
    for (const formats::MeshPart* part : parts)
        for (std::size_t k = 0; k + 2 < part->corners(); k += 3) {
            const float* a = part->pos(k);
            const float* b = part->pos(k + 1);
            const float* c = part->pos(k + 2);
            for (const float* p : {a, b, c}) put(int(std::floor((p[0] - g.profX0) / R)), int(std::floor((p[2] - g.profZ0) / R)), p[1]);
            const float den = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]);
            if (std::abs(den) < 1e-6f) continue;  // edge-on from above (its corners are in)
            const int ix0 = int(std::floor((std::min({a[0], b[0], c[0]}) - g.profX0) / R));
            const int ix1 = int(std::floor((std::max({a[0], b[0], c[0]}) - g.profX0) / R));
            const int iz0 = int(std::floor((std::min({a[2], b[2], c[2]}) - g.profZ0) / R));
            const int iz1 = int(std::floor((std::max({a[2], b[2], c[2]}) - g.profZ0) / R));
            for (int iz = iz0; iz <= iz1; ++iz)
                for (int ix = ix0; ix <= ix1; ++ix) {
                    const float px = g.profX0 + (float(ix) + 0.5f) * R, pz = g.profZ0 + (float(iz) + 0.5f) * R;
                    const float l0 = ((b[2] - c[2]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[2])) / den;
                    const float l1 = ((c[2] - a[2]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[2])) / den;
                    const float l2 = 1 - l0 - l1;
                    if (l0 < 0 || l1 < 0 || l2 < 0) continue;
                    put(ix, iz, l0 * a[1] + l1 * b[1] + l2 * c[1]);
                }
        }
}

// Carried cargo (owner 2026-11-25: a carried harvester cut through the PS1 carryall; 2026-11-27: it hung far below
// the carryall). The simulation keeps the cargo 10 px under its carrier (World::dragCargo, a delivery's cargo at
// posZ - 10 px), as the sprites do; a model's height is more than that. The separation the pair needs is measured
// on the two height profiles (both share the facing, so model space lines up): the cargo is raised until, in some
// column, its top comes within kHangGap of the carrier's underside - snug under the fuselage, not under the lowest
// point of the whole craft (the Reimagined carryall's gantry legs at its tail hang 4 px below its belly, behind the
// cargo). Render-only: between 40 px and 10 px of carrier height (smoothstep) the missing separation moves from the
// cargo (lowered in the air) to the carrier (lifted near the ground), so a delivery still touches down on its cell and
// a pickup lands the carryall on the cargo's roof.
float ModelRenderer::hangExtra(int carrierType, int cargoType) const {
    auto model = [&](int t) -> const GpuModel* {
        if (t < 0 || t >= int(unitModel_.size())) return nullptr;
        const int mi = unitModel_[std::size_t(t)];
        return mi >= 0 && mi < int(gpu_.size()) ? &gpu_[std::size_t(mi)] : nullptr;
    };
    const GpuModel* c = model(carrierType);
    const GpuModel* v = model(cargoType);
    if (!c || !v) return 0;
    const std::uint32_t key = std::uint32_t(carrierType) << 16 | std::uint32_t(cargoType & 0xffff);
    if (const auto it = hangPair_.find(key); it != hangPair_.end()) return it->second;
    constexpr float kSimHang = 10, kHangGap = 3;  // px: the simulation's hang, the air under the belly
    float sep = v->top - c->bottom;               // (the bounding boxes: the PS1 models, as before)
    // The PS1 models keep the bounding-box fit (their carryall's open frame would take the small harvester in).
    static const bool boxes = std::getenv("D2K_CARGO_HANG_BOX") != nullptr;  // A/B: the old bounding-box fit
    if (!boxes && source_ == Source::Pack && c->profW > 0 && v->profW > 0) {
        constexpr float R = GpuModel::kProfileRes;
        static const bool maxFit = std::getenv("D2K_CARGO_HANG_MAXFIT") != nullptr;  // A/B: the maximum of the columns
        std::vector<float> cols;
        float s = -std::numeric_limits<float>::infinity();
        for (int iz = 0; iz < v->profH; ++iz)
            for (int ix = 0; ix < v->profW; ++ix) {
                const float top = v->over[std::size_t(iz) * std::size_t(v->profW) + std::size_t(ix)];
                if (!(top > -1e30f)) continue;
                const int cx = int(std::lround((v->profX0 - c->profX0) / R)) + ix, cz = int(std::lround((v->profZ0 - c->profZ0) / R)) + iz;
                if (cx < 0 || cz < 0 || cx >= c->profW || cz >= c->profH) continue;
                const float bottom = c->under[std::size_t(cz) * std::size_t(c->profW) + std::size_t(cx)];
                if (bottom < 1e30f) s = std::max(s, top - bottom), cols.push_back(top - bottom);
            }
        if (s > -1e30f) sep = maxFit ? s : hangSeparation(std::move(cols));
    }
    const float e = std::max(0.0f, sep + kHangGap - kSimHang);
    hangPair_[key] = e;
    return e;
}

float ModelRenderer::flyerHang(const game::World& w, const game::Unit& u, int type, float height) const {
    static const bool off = std::getenv("D2K_CARGO_HANG_OFF") != nullptr;  // A/B: the simulation's 10 px only
    if (off || u.side < 0 || u.side >= int(w.sides().size()) || u.type < 0 || u.type >= int(t_.bin.unitCount)) return 0;
    auto blend = [](float carrierHeight) {  // 0 at 10 px .. 1 at 40 px
        const float t = std::clamp((carrierHeight - 10.0f) / 30.0f, 0.0f, 1.0f);
        return t * t * (3 - 2 * t);
    };
    const auto& side = w.sides()[std::size_t(u.side)];
    constexpr std::uint32_t kFlyer = 0x40, kCarrying = 0x100, kDeliveryCargo = 0x20000000;
    if (type != u.type)  // a delivery's cargo: u is its carrier, the cargo hangs at height = carrier - 10
        return -std::min(hangExtra(u.type, type) * blend(height + 10), height);
    if (!(u.flags & kFlyer)) {  // a carried unit: find its carryall (World::dragCargo)
        if (!(u.flags & kCarrying)) return 0;
        for (int i = side.firstUnit; i >= 0; i = side.nextObject(i)) {
            const auto& c = side.units[std::size_t(i)];
            if (c.alive && (c.flags & kFlyer) && (c.flags & kCarrying) && c.enemyIndex == u.index && c.type >= 0 &&
                c.type < int(t_.bin.unitCount) && t_.bin.units[c.type].specialBehavior == game::behaviour::kCarryall)
                return -std::min(hangExtra(c.type, u.type) * blend(height + 10), height);
        }
        return 0;
    }
    const int sb = t_.bin.units[u.type].specialBehavior;
    if (sb != game::behaviour::kCarryall && sb != game::behaviour::kFrigate) return 0;
    int cargo = -1;
    if (u.flags & kDeliveryCargo) {
        const int c = side.deliveries[std::size_t(u.lastMoved % 10)].units[0];
        if (c < 0xfe) cargo = c;
    } else if (sb == game::behaviour::kCarryall && u.enemyIndex != game::kNoIndex) {
        // carrying it, or coming down to pick it up (it waits for the airlift)
        const auto& v = side.units[std::size_t(u.enemyIndex) % side.units.size()];
        if (v.alive && (((u.flags & kCarrying) && (v.flags & kCarrying)) || v.state == game::UnitState::AwaitingAirlift)) cargo = v.type;
    }
    const std::uint32_t key = std::uint32_t(u.side) << 16 | std::uint32_t(u.index);
    float e = 0;
    if (cargo >= 0) {
        e = hangExtra(u.type, cargo);
        hangExtra_[key] = e;
    } else if (const auto it = hangExtra_.find(key); it != hangExtra_.end() && blend(height) < 1) {
        // Just let go: a delivery carryall waits over its cargo's roof (carryallDrop holds it at 10 px while the
        // dropped unit is still on the cell), then climbs from there - the lift stays until it is up (owner
        // 2026-11-27: dropping it at the release sank the carryall 23 px into the harvester in one frame).
        e = it->second;
    } else {
        hangExtra_.erase(key);
    }
    return e * (1 - blend(height));
}

// A model with a simplified version (Reimagined pack, KEY_lod1.glb) uses it while a tile at its place
// spans fewer than lodPxPerTile_ view pixels (D2K_MODEL_LOD=px: another threshold, 0 = always the full
// model, 9999 = always the simplified one).
bool ModelRenderer::smallOnScreen(const ModelFrame& f, const GpuModel& g, const Vec3& at) const {
    if (!g.hasLod) return false;
    float x0, y0, x1, y1, x2, y2;
    if (!f.camera->project(at, x0, y0) || !f.camera->project(Vec3{at.x + 32, at.y, at.z}, x1, y1) ||
        !f.camera->project(Vec3{at.x, at.y, at.z + 32}, x2, y2))
        return false;
    const float px = std::max(std::hypot(x1 - x0, y1 - y0), std::hypot(x2 - x0, y2 - y0));
    return px < lodPxPerTile_;
}

void ModelRenderer::addUnit(const ModelFrame& f, const game::World& w, int sideIdx, const game::Unit& u, int type,
                            float height, bool flying) {
    if (type < 0 || type >= int(unitModel_.size()) || spriteInfantry(type)) return;
    const int mi = unitModel_[std::size_t(type)];
    if (mi < 0 || mi >= int(gpu_.size())) return;
    Draw d;
    d.model = mi;
    d.alpha = 1;
    if (u.flags & 0x4) {
        if (u.side != f.playerSide) return;
        d.alpha = 0.5f;
    } else if (u.stealthTimer != 0) {
        d.alpha = 0.5f;
    }
    if (flying) {
        d.air = true;
        d.alpha *= flyerFade_;  // (collect: the fade at the edge of the shroud; 1 elsewhere)
    }
    d.flash = (u.flicker & 2) ? 0.43f : 0.0f;
    Mat4 tilt;
    Vec3 at;
    easeInfantryYaw(f, u, type, mi);
    if (!unitPlacement(*f.terrain, w, u, type, height, flying, d.bodyM, d.turretM, tilt, at)) return;
    const float gx = at.x, gy = at.z;  // (a docking harvester: shifted)
    const float ground = flying ? f.terrain->height(gx, gy) : at.y - height;  // the shadow's ground (a flyer's: the real one)
    float sx, sy;
    if (!f.camera->project(at, sx, sy)) return;
    const float margin = 400;
    if (sx < -margin || sy < -margin || sx > f.camera->viewW() + margin || sy > f.camera->viewH() + margin) return;
    const GpuModel& g = gpu_[std::size_t(mi)];
    d.turret = g.turret.count > 0;
    if (const UnitPose p = unitPose(u, type, mi); p.anim >= 0 || p.bodyPose >= 0 || p.framed) {
        d.palette = paletteFor(mi, p.anim, p.time);
        if (p.bodyPose >= 0 && std::size_t(p.bodyPose) < g.bodyPoses.size() && g.bodyPoses[std::size_t(p.bodyPose)].count)
            d.bodyPose = p.bodyPose;
        d.alpha *= p.alpha;
    }
    // Flyer motion's wing beat (docs/3d-models.md "Wing beat"): the blended pose of this frame's beat phase.
    const AnimInfo* beat = nullptr;
    if (flying && type == u.type && (u.flags & 0x40) && flyerMotion() && std::size_t(mi) < anim_.size() &&
        anim_[std::size_t(mi)].beatFirst >= 0) {
        beat = &anim_[std::size_t(mi)];
        const float ph = WingBeat::phase(float(flyClock_), u.index);
        const int k = beat->beatFirst + int(ph * float(WingBeat::kPhases) + 0.5f) % WingBeat::kPhases;
        if (std::size_t(beat->ghostFirst + 1) < g.bodyPoses.size() && g.bodyPoses[std::size_t(k)].count) {
            d.bodyPose = k;
            d.palette = -1;
        } else {
            beat = nullptr;
        }
    }
    if (const render::SmoothDrive::Out* dr = drive_ && type == u.type ? drive_->out(u.side, u.index) : nullptr) {
        // Smooth driving: the wheels turn and the tracks run as it drives (skeleton wheel nodes: the
        // palette; wheels / links baked into the body: model_vs, render3d/model_drive.hpp).
        const float spin = dr->spin * (3.14159265f / 16.0f);
        if (d.palette < 0 && d.bodyPose < 0) d.palette = wheelPalette(mi, -1, 0, dr->odometer, spin);
        // D2K_GEAR_ODO=px[,radians] (checks): added to every vehicle's odometer / spin (parked ones show the motion).
        static const std::pair<float, float> extra = [] {
            float v[2] = {0, 0};
            if (const char* e = std::getenv("D2K_GEAR_ODO")) std::sscanf(e, "%f,%f", &v[0], &v[1]);
            return std::pair<float, float>{v[0], v[1]};
        }();
        if (d.bodyPose < 0) d.drive[0] = 1, d.drive[1] = dr->odometer + extra.first, d.drive[2] = spin + extra.second;
    }
    float bodyF = 0, turretF = 0;
    drawnFacing(u, type, bodyF, turretF);
    d.shadowM = translate(gx, ground + 0.6f, gy) * tilt * yawM(facingAngle(bodyF));
    {  // projected shadow plane: the ground under the unit (sloped like the unit; flyers: level)
        Vec3 n{0, 1, 0};
        if (!flying) n = Vec3{tilt.m[4], tilt.m[5], tilt.m[6]};
        d.plane[0] = n.x;
        d.plane[1] = n.y;
        d.plane[2] = n.z;
        d.plane[3] = n.x * gx + n.y * ground + n.z * gy;
    }
    if (!flying) d.dustBand = std::clamp(0.15f * g.top, 2.5f, 6.0f);  // Realistic grade: sand over the running gear
    const int house = render::sideColour(w, sideIdx);
    const formats::Rgba c = colours_[std::size_t(std::clamp(house, 0, formats::kColourRows - 1))][8];
    d.house[0] = float(c & 0xFF) / 255.0f;
    d.house[1] = float((c >> 8) & 0xFF) / 255.0f;
    d.house[2] = float((c >> 16) & 0xFF) / 255.0f;
    d.lod = d.bodyPose < 0 && smallOnScreen(f, g, at);
    draws_.push_back(d);
    if (beat)  // the faint wings at both stroke ends: the beat reads as a blur at 60 fps instead of strobing
        for (int e = 0; e < 2; ++e) {
            Draw gd = d;
            gd.bodyPose = beat->ghostFirst + e;
            gd.alpha = d.alpha * WingBeat::kGhostAlpha;
            gd.ghost = true;
            gd.turret = false;
            gd.walkRef = 0;
            if (g.bodyPoses[std::size_t(gd.bodyPose)].count) draws_.push_back(gd);
        }
}

// Drop-in (render/building_dropin.hpp): the build-up / sale progress of a building whose model drops
// in (the setting on, a model, not a wall / concrete), else < 0.
float ModelRenderer::dropInProgress(const game::Building& b) const {
    if (!dropIn_ || !active() || b.type < 0 || b.type >= int(buildingModel_.size()) || buildingModel_[std::size_t(b.type)] < 0)
        return -1;
    if (!render::dropInType(t_.bin.buildings[b.type])) return -1;
    return render::buildupProgress(t_, b, tickFrac_);
}

float ModelRenderer::buildingDropIn(const game::World& w, int side, int building) const {
    if (side < 0 || side >= int(w.sides().size())) return -1;
    const auto& sd = w.sides()[std::size_t(side)];
    if (building < 0 || building >= int(sd.buildings.size())) return -1;
    const game::Building& b = sd.buildings[std::size_t(building)];
    if (!b.alive) return -1;
    if (assemble_) {  // the lamps of an assembling building fade in with the same curve (dropInPose.light)
        const float p = assembleProgress(side, building, b);
        return p == -2.0f ? 1.0f : p;
    }
    return dropInProgress(b);
}

// Assemble (render/building_assemble.hpp): buildings in build-up when the renderer first sees a world
// (mission start, a loaded save, the models arriving late) stand finished; an entry goes once its
// building is complete or gone.
bool ModelRenderer::isSettled(int side, int index, const game::Building& b) const {
    for (const Settled& s : settled_)
        if (s.side == side && s.index == index && s.type == b.type && s.tileX == b.tileX && s.tileY == b.tileY) return true;
    return false;
}

void ModelRenderer::updateSettled(const game::World& w) {
    constexpr std::uint32_t kBusy = game::building_flags::kBuildup | game::building_flags::kSelling;
    if (settleNext_) {
        settleNext_ = false;
        settled_.clear();
        // D2K_BUILDUP (the build-up check, platform/session.cpp) puts buildings into build-up before the
        // first frame on purpose: they are shown, not settled.
        static const bool check = std::getenv("D2K_BUILDUP") != nullptr;
        if (!check)
            for (int s = 0; s < int(w.sides().size()); ++s) {
                const auto& sd = w.sides()[std::size_t(s)];
                for (int i = sd.firstBuilding; i >= 0; i = sd.nextObject(i)) {
                    const auto& b = sd.buildings[std::size_t(i)];
                    if (b.alive && (b.flags & kBusy)) settled_.push_back({s, i, b.type, b.tileX, b.tileY});
                }
            }
        return;
    }
    std::erase_if(settled_, [&](const Settled& e) {
        if (e.side < 0 || e.side >= int(w.sides().size())) return true;
        const auto& sd = w.sides()[std::size_t(e.side)];
        if (e.index < 0 || e.index >= int(sd.buildings.size())) return true;
        const auto& b = sd.buildings[std::size_t(e.index)];
        return !b.alive || !(b.flags & game::building_flags::kBuildup) || b.type != e.type || b.tileX != e.tileX ||
               b.tileY != e.tileY;
    });
}

float ModelRenderer::assembleProgress(int side, int index, const game::Building& b) const {
    if (!assemble_ || !active() || b.type < 0 || b.type >= int(buildingModel_.size())) return -1;
    const int mi = buildingModel_[std::size_t(b.type)];
    if (mi < 0 || std::size_t(mi) >= assembly_.size() || assembly_[std::size_t(mi)].empty()) return -1;
    if (!render::dropInType(t_.bin.buildings[b.type])) return -1;  // walls / concrete keep the rising cut
    const float p = render::buildupProgress(t_, b, tickFrac_);
    if (p < 0) return -1;
    if ((b.flags & game::building_flags::kBuildup) && isSettled(side, index, b)) return -2;
    return p;
}

float ModelRenderer::buildingAssembly(const game::World& w, int side, int building,
                                      std::vector<render::AssemblyPartWorld>* parts) const {
    if (parts) parts->clear();
    if (side < 0 || side >= int(w.sides().size())) return -1;
    const auto& sd = w.sides()[std::size_t(side)];
    if (building < 0 || building >= int(sd.buildings.size())) return -1;
    const game::Building& b = sd.buildings[std::size_t(building)];
    if (!b.alive) return -1;
    const float p = assembleProgress(side, building, b);
    if (p < 0 || !parts) return p < 0 ? -1.0f : p;
    static const Terrain kFlat;  // only the origin is needed (heights are above the building's ground)
    Mat4 body, turret;
    float groundY = 0;
    if (!buildingPlacement(kFlat, b, body, turret, groundY)) return -1;
    auto xf = [&](const float* q) {
        const float* m = body.m;
        return Vec3{m[0] * q[0] + m[4] * q[1] + m[8] * q[2] + m[12], m[1] * q[0] + m[5] * q[1] + m[9] * q[2] + m[13],
                    m[2] * q[0] + m[6] * q[1] + m[10] * q[2] + m[14]};
    };
    for (const AssemblyPart& a : assembly_[std::size_t(buildingModel_[std::size_t(b.type)])].parts) {
        render::AssemblyPartWorld o;
        const Vec3 foot = xf(a.pivot);
        o.x = foot.x;
        o.y = foot.z;
        o.z = foot.y - groundY;
        o.w = a.hi[0] - a.lo[0];
        o.d = a.hi[2] - a.lo[2];
        o.h = a.hi[1] - a.lo[1];
        o.t0 = a.t0;
        o.t1 = a.t0 + a.dur;
        o.motion = a.motion;
        parts->push_back(o);
    }
    return p;
}

// Where a building's model stands (docs/3d-models.md "Placement"): the origin by the model's
// anchor (glTF: the centre of the occupied cells, the model already moved onto them at load), on
// the levelled foundation of its cells (Terrain::updateFoundations; the highest ground of the art
// box before the terrain has levelled a new building), lifted 0.75 px against z-fighting of flat
// parts (build-up / selling: model_fs cuts it, render/buildup_fx.hpp).
bool ModelRenderer::buildingPlacement(const Terrain& terr, const game::Building& b, Mat4& body, Mat4& turret,
                                      float& groundY) const {
    if (!b.alive || b.type < 0 || b.type >= int(buildingModel_.size())) return false;
    const int mi = buildingModel_[std::size_t(b.type)];
    if (mi < 0 || mi >= int(models_.size())) return false;
    const formats::Model3D& m = models_[std::size_t(mi)];
    const auto& t = t_.bin.buildings[b.type];
    const int fw = std::max(1, int(t.artWidth) / 32), fh = std::max(1, int(t.artHeight) / 32);
    float ox, oz, cox, coz;
    int cx0, cy0, cx1, cy1;
    footprintOrigin(t, cox, coz, cx0, cy0, cx1, cy1);
    if (m.anchor == formats::Model3D::Anchor::ArtTopLeft) {
        ox = float(b.tileX * 32);
        oz = float(b.tileY * 32);
    } else if (m.anchor == formats::Model3D::Anchor::ArtBottomLeft) {
        ox = float(b.tileX * 32);
        oz = float((b.tileY + fh) * 32);
    } else {  // centre of the occupied cells
        ox = float(b.tileX * 32) + cox;
        oz = float(b.tileY * 32) + coz;
    }
    groundY = terr.foundationAt(b.tileX + cx0, b.tileY + cy0,
                                terr.maxHeight(b.tileX, b.tileY, b.tileX + fw - 1, b.tileY + fh - 1));
    // (build-up / selling: the whole model stands; the draw cuts it, render/buildup_fx.hpp)
    body = translate(ox, groundY + 0.75f, oz);
    // Drop-in (render/building_dropin.hpp): lifted while it falls, squashed on landing, the footprint
    // spreading about its centre while it unfolds (model_vs unfolds the height bands).
    if (const float p = dropInProgress(b); p >= 0) {
        const render::DropInPose dp = render::dropInPose(p, render::dropInFromGround(t), std::max(std::size_t(mi) < modelTop_.size() ? modelTop_[std::size_t(mi)] : 0.0f, 2.0f));
        const float cx = float(b.tileX * 32) + cox, cz = float(b.tileY * 32) + coz, cy = groundY + 0.75f;
        body = translate(cx, cy + dp.lift, cz) * scaleXYZ(dp.spread, dp.squash, dp.spread) * translate(-cx, -cy, -cz) * body;
    }
    const bool turns = t.barrelArt >= 0 || t.actLikeTurret;
    // PS1 turret heads rest facing north (PS1 +z), as facing 0.
    const float a = turns ? facingAngle(b.facing) : 0.0f;
    turret = body * translate(m.turretPivot[0], m.turretPivot[1], m.turretPivot[2]) * yawM(a) *
             translate(-m.turretPivot[0], -m.turretPivot[1], -m.turretPivot[2]);
    return true;
}

// The deck of a building model under (wx, wy): the highest of its surfaces at most Deck::kCap px
// above its ground near there (a pad, a dock, a platform), as extra height above the terrain (the
// levelled foundation under the building). 0 = no building model / no deck there.
float ModelRenderer::groundOffset(const game::World& w, float wx, float wy) const {
    if (!active()) return 0;
    return deckAt(w, wx, wy, int(std::floor(wx / 32)), int(std::floor(wy / 32)));
}

// Walkable cells (docs/3d-models.md "Walkable cells"): the footprint cells units drive over (the
// front row of most buildings, the refinery's dock and back corner, the repair pad's corners).
std::uint32_t ModelRenderer::walkMask(int type) const {
    if (type < 0 || type >= int(buildingModel_.size()) || buildingModel_[std::size_t(type)] < 0) return 0;
    const auto& bt = t_.bin.buildings[type];
    return bt.tilesOccupiedAll & ~bt.tilesOccupiedSolid & 0xFFFFu;
}

// A unit billboard (types without a model) on a walkable cell of a building model: pulled 14 px
// towards the eye, about the depth of the model's parts over the cell in front of it.
float ModelRenderer::walkableBias(const game::World& w, float wx, float wy) const {
    if (!active() || !walkPipe_) return 0;
    const int cx = int(std::floor(wx / 32)), cy = int(std::floor(wy / 32));
    for (const auto& side : w.sides())
        for (int bi = side.firstBuilding; bi >= 0; bi = side.nextObject(bi)) {
            const game::Building& b = side.buildings[std::size_t(bi)];
            if (!b.alive) continue;
            const int dx = cx - b.tileX, dy = cy - b.tileY;
            if (dx < 0 || dy < 0 || dx > 3 || dy > 3) continue;
            if (walkMask(b.type) & (1u << (dy * 4 + dx))) return 14.0f;
        }
    return 0;
}

// Only where the original game has units standing on a building (its 2D drawing puts them over
// the building's base frame): the refinery's dock cell (exit point 1: World::refineryDock), every
// cell of a repair pad, the exit cell of a light / heavy factory (the cells spawn.cpp marks
// kExitTile). A unit merely crossing the walkable front row of another building, or infantry
// walking into a building to capture it, stays on the ground.
float ModelRenderer::deckAt(const game::World& w, float wx, float wy, int cx, int cy) const {
    for (const auto& side : w.sides())
        for (int bi = side.firstBuilding; bi >= 0; bi = side.nextObject(bi)) {
            const game::Building& b = side.buildings[std::size_t(bi)];
            if (!b.alive || b.type < 0 || b.type >= int(buildingModel_.size())) continue;
            const int dx = cx - b.tileX, dy = cy - b.tileY;
            if (dx < 0 || dy < 0 || dx > 3 || dy > 3) continue;
            const auto& bt = t_.bin.buildings[b.type];
            if (!(bt.tilesOccupiedAll & (1u << (dy * 4 + dx)))) continue;
            namespace bb = game::building_behaviour;
            const bool deck = (bt.specialBehavior == bb::kRefinery && dx == bt.exitPoint1X && dy == bt.exitPoint1Y) ||
                              bt.specialBehavior == bb::kRepairPad ||
                              (bt.specialBehavior == bb::kHeavyFactory && dx == 0 && dy == 2) ||
                              (bt.specialBehavior == bb::kLightFactory && dx == 2 && dy == 1);
            if (!deck) return 0;
            const int mi = buildingModel_[std::size_t(b.type)];
            if (mi < 0 || mi >= int(decks_.size()) || decks_[std::size_t(mi)].y.empty()) return 0;
            const Deck& dk = decks_[std::size_t(mi)];
            Mat4 body, turret;
            float groundY = 0;
            static const Terrain kFlat;  // only the origin and the growth are needed here
            if (!buildingPlacement(kFlat, b, body, turret, groundY)) return 0;
            const float grow = body.m[5];
            const float mx = wx - body.m[12], mz = wy - body.m[14];
            float best = -1;
            for (const float o : {0.0f, -5.0f, 5.0f})
                for (const float p : {0.0f, -5.0f, 5.0f}) {
                    const int ix = int(std::floor((mx + o - dk.x0) / Deck::kRes));
                    const int iz = int(std::floor((mz + p - dk.z0) / Deck::kRes));
                    if (ix < 0 || iz < 0 || ix >= dk.w || iz >= dk.h) continue;
                    best = std::max(best, dk.y[std::size_t(iz) * std::size_t(dk.w) + std::size_t(ix)]);
                }
            return best > 0 ? 0.75f + best * grow : 0.0f;
        }
    return 0;
}

// A harvester docking / unloading at its refinery (states 14-16: animFrame 1..10 on the dock cell,
// facing 12; MapRenderer::drawUnit draws its EX_HARV frames at its own position): the redesigned
// refineries and the harvester were matched in the 45-degree 2D picture, where a point further
// north and lower lands on the same pixel as one further south and higher; in 3D the pipe of a
// harvester on the dock cell's centre ends ~15 px north of the inlet. So the model backs onto the
// inlet: the plan shift from the pipe's nozzle (final pose) to the refinery model's fx_inlet anchor,
// eased in over the first 7 docking frames (the pipe telescopes out in frames 8-10).
bool ModelRenderer::dockOffset(const game::World& w, const game::Unit& u, int mi, float gx, float gy, float& ox, float& oz) const {
    ox = oz = 0;
    if (u.animFrame == 0 || mi < 0 || std::size_t(mi) >= dockTip_.size() || !dockTip_[std::size_t(mi)].valid) return false;
    if (u.side >= w.sides().size()) return false;
    const auto& sd = w.sides()[u.side];
    if (u.refineryIndex < 0 || u.refineryIndex >= int(sd.buildings.size())) return false;
    const game::Building& b = sd.buildings[std::size_t(u.refineryIndex)];
    if (!b.alive || b.type < 0 || b.type >= int(buildingModel_.size())) return false;
    const auto& bt = t_.bin.buildings[b.type];
    if (bt.specialBehavior != game::building_behaviour::kRefinery) return false;
    if (u.blockFromX != b.tileX + bt.exitPoint1X || u.blockFromY != b.tileY + bt.exitPoint1Y) return false;
    const int bm = buildingModel_[std::size_t(b.type)];
    if (bm < 0) return false;
    const formats::Model3D* rm = &models_[std::size_t(bm)];
    const formats::Model3D::AnchorPoint* inlet = nullptr;
    for (const auto& an : rm->anchors)
        if (an.name.rfind("fx_inlet", 0) == 0) {
            inlet = &an;
            break;
        }
    if (!inlet) return false;
    Mat4 body, turret;
    float groundY = 0;
    static const Terrain kFlat;
    if (!buildingPlacement(kFlat, b, body, turret, groundY)) return false;
    const Vec4 target = body * Vec4{inlet->pos[0], inlet->pos[1], inlet->pos[2], 1};
    const DockTip& tip = dockTip_[std::size_t(mi)];
    const float a = facingAngle(u.facing), c = std::cos(a), s = std::sin(a);
    const float nx = gx + c * tip.x - s * tip.z, nz = gy + s * tip.x + c * tip.z;
    float dx = target.x - nx, dz = target.z - nz;
    const float len = std::sqrt(dx * dx + dz * dz);
    constexpr float kMax = 32;  // px: a refinery model without a matching inlet does not drag it away
    if (len > kMax) return false;
    const float k = std::min(1.0f, float(u.animFrame) / 7.0f);
    ox = dx * k;
    oz = dz * k;
    return true;
}

void ModelRenderer::buildDeck(int mi) {
    if (decks_.size() <= std::size_t(mi)) decks_.resize(std::size_t(mi) + 1);
    Deck& dk = decks_[std::size_t(mi)];
    dk = Deck{};
    const formats::Model3D& m = models_[std::size_t(mi)];
    float x0, z0, x1, z1;
    if (!planBounds(m, x0, z0, x1, z1)) return;
    dk.x0 = std::floor(x0);
    dk.z0 = std::floor(z0);
    dk.w = int(std::ceil((x1 - dk.x0) / Deck::kRes)) + 1;
    dk.h = int(std::ceil((z1 - dk.z0) / Deck::kRes)) + 1;
    if (dk.w <= 0 || dk.h <= 0 || dk.w * dk.h > (1 << 20)) {
        dk = Deck{};
        return;
    }
    dk.y.assign(std::size_t(dk.w) * std::size_t(dk.h), -1.0f);
    // Rasterise every triangle top-down; keep per cell the highest surface at most kCap.
    for (const auto* part : {&m.body, &m.house})
        for (std::size_t t = 0; t + 2 < part->corners(); t += 3) {
            const float* a = part->pos(t);
            const float* b = part->pos(t + 1);
            const float* c = part->pos(t + 2);
            if (std::min({a[1], b[1], c[1]}) > Deck::kCap) continue;
            const float ax = (a[0] - dk.x0) / Deck::kRes, az = (a[2] - dk.z0) / Deck::kRes;
            const float bx = (b[0] - dk.x0) / Deck::kRes, bz = (b[2] - dk.z0) / Deck::kRes;
            const float cx = (c[0] - dk.x0) / Deck::kRes, cz = (c[2] - dk.z0) / Deck::kRes;
            const float den = (bz - cz) * (ax - cx) + (cx - bx) * (az - cz);
            if (std::abs(den) < 1e-6f) continue;  // vertical (walls): no deck
            const int i0 = std::max(0, int(std::floor(std::min({ax, bx, cx}))));
            const int i1 = std::min(dk.w - 1, int(std::ceil(std::max({ax, bx, cx}))));
            const int j0 = std::max(0, int(std::floor(std::min({az, bz, cz}))));
            const int j1 = std::min(dk.h - 1, int(std::ceil(std::max({az, bz, cz}))));
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i) {
                    const float px = float(i) + 0.5f, pz = float(j) + 0.5f;
                    const float l0 = ((bz - cz) * (px - cx) + (cx - bx) * (pz - cz)) / den;
                    const float l1 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) / den;
                    const float l2 = 1 - l0 - l1;
                    if (l0 < -1e-4f || l1 < -1e-4f || l2 < -1e-4f) continue;
                    const float y = l0 * a[1] + l1 * b[1] + l2 * c[1];
                    if (y > Deck::kCap) continue;
                    float& d = dk.y[std::size_t(j) * std::size_t(dk.w) + std::size_t(i)];
                    d = std::max(d, y);
                }
        }
}

const ModelRenderer::Roof& ModelRenderer::roof(int mi) const {
    if (roofs_.size() <= std::size_t(mi)) roofs_.resize(std::size_t(mi) + 1);
    Roof& rf = roofs_[std::size_t(mi)];
    if (rf.built) return rf;
    rf.built = true;
    const formats::Model3D& m = models_[std::size_t(mi)];
    float x0, z0, x1, z1;
    if (!planBounds(m, x0, z0, x1, z1)) return rf;
    rf.x0 = std::floor(x0);
    rf.z0 = std::floor(z0);
    rf.w = int(std::ceil((x1 - rf.x0) / Roof::kRes)) + 1;
    rf.h = int(std::ceil((z1 - rf.z0) / Roof::kRes)) + 1;
    if (rf.w <= 0 || rf.h <= 0 || rf.w * rf.h > (1 << 18)) {
        rf.w = rf.h = 0;
        return rf;
    }
    rf.y.assign(std::size_t(rf.w) * std::size_t(rf.h), -1.0f);
    // As buildDeck: rasterise every (non-vertical) triangle top-down, keep the highest surface.
    for (const auto* part : {&m.body, &m.house, &m.turret})
        for (std::size_t t = 0; t + 2 < part->corners(); t += 3) {
            const float* a = part->pos(t);
            const float* b = part->pos(t + 1);
            const float* c = part->pos(t + 2);
            const float ax = (a[0] - rf.x0) / Roof::kRes, az = (a[2] - rf.z0) / Roof::kRes;
            const float bx = (b[0] - rf.x0) / Roof::kRes, bz = (b[2] - rf.z0) / Roof::kRes;
            const float cx = (c[0] - rf.x0) / Roof::kRes, cz = (c[2] - rf.z0) / Roof::kRes;
            const float den = (bz - cz) * (ax - cx) + (cx - bx) * (az - cz);
            if (std::abs(den) < 1e-6f) continue;
            const int i0 = std::max(0, int(std::floor(std::min({ax, bx, cx}))));
            const int i1 = std::min(rf.w - 1, int(std::ceil(std::max({ax, bx, cx}))));
            const int j0 = std::max(0, int(std::floor(std::min({az, bz, cz}))));
            const int j1 = std::min(rf.h - 1, int(std::ceil(std::max({az, bz, cz}))));
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i) {
                    const float px = float(i) + 0.5f, pz = float(j) + 0.5f;
                    const float l0 = ((bz - cz) * (px - cx) + (cx - bx) * (pz - cz)) / den;
                    const float l1 = ((cz - az) * (px - cx) + (ax - cx) * (pz - cz)) / den;
                    const float l2 = 1 - l0 - l1;
                    if (l0 < -1e-4f || l1 < -1e-4f || l2 < -1e-4f) continue;
                    const float y = l0 * a[1] + l1 * b[1] + l2 * c[1];
                    float& d = rf.y[std::size_t(j) * std::size_t(rf.w) + std::size_t(i)];
                    d = std::max(d, y);
                    rf.maxY = std::max(rf.maxY, y);
                }
        }
    return rf;
}

// The model's top surface near (gx, gy): the nearest roof cell within 16 px that stands at least a
// third of the model's height (fires burn on the building, not on its low apron or the ground).
bool ModelRenderer::buildingSurface(const game::World& w, const Terrain& terr, int side, int building, float& gx,
                                    float& gy, float& top) const {
    if (!active() || side < 0 || side >= int(w.sides().size())) return false;
    const auto& sd = w.sides()[std::size_t(side)];
    if (building < 0 || building >= int(sd.buildings.size())) return false;
    const game::Building& b = sd.buildings[std::size_t(building)];
    Mat4 body, turret;
    float groundY = 0;
    if (!buildingPlacement(terr, b, body, turret, groundY)) return false;
    const int mi = buildingModel_[std::size_t(b.type)];
    const Roof& rf = roof(mi);
    if (rf.w == 0 || rf.maxY <= 1) return false;
    const float mx = gx - body.m[12], mz = gy - body.m[14];
    const float want = std::max(4.0f, rf.maxY * 0.33f);
    const int ci = int(std::floor((mx - rf.x0) / Roof::kRes)), cj = int(std::floor((mz - rf.z0) / Roof::kRes));
    const int R = int(std::ceil(16.0f / Roof::kRes));
    float best = 1e30f;
    int bi = -1, bj = -1;
    for (int j = cj - R; j <= cj + R; ++j)
        for (int i = ci - R; i <= ci + R; ++i) {
            if (i < 0 || j < 0 || i >= rf.w || j >= rf.h) continue;
            if (rf.y[std::size_t(j) * std::size_t(rf.w) + std::size_t(i)] < want) continue;
            const float d = float((i - ci) * (i - ci) + (j - cj) * (j - cj));
            if (d < best) best = d, bi = i, bj = j;
        }
    if (bi < 0) return false;
    gx = body.m[12] + rf.x0 + (float(bi) + 0.5f) * Roof::kRes;
    gy = body.m[14] + rf.z0 + (float(bj) + 0.5f) * Roof::kRes;
    top = body.m[13] + rf.y[std::size_t(bj) * std::size_t(rf.w) + std::size_t(bi)] * body.m[5];
    return true;
}

// ---- Picking (docs/3d-mode.md "Picking") ----
namespace {
// The ray (o, d) in the model space of the affine matrix M (column-major): o' = M^-1 o, d' = A^-1 d
// (A = M's 3x3 part), so the ray parameter t is the same in both spaces. False = singular.
bool rayToModel(const Mat4& M, const Vec3& o, const Vec3& d, Vec3& mo, Vec3& md) {
    const float a = M.at(0, 0), b = M.at(0, 1), c = M.at(0, 2);
    const float e = M.at(1, 0), f = M.at(1, 1), g = M.at(1, 2);
    const float h = M.at(2, 0), i = M.at(2, 1), j = M.at(2, 2);
    const float det = a * (f * j - g * i) - b * (e * j - g * h) + c * (e * i - f * h);
    if (std::abs(det) < 1e-9f) return false;
    const float k = 1.0f / det;
    const float inv[9] = {(f * j - g * i) * k, (c * i - b * j) * k, (b * g - c * f) * k,
                          (g * h - e * j) * k, (a * j - c * h) * k, (c * e - a * g) * k,
                          (e * i - f * h) * k, (b * h - a * i) * k, (a * f - b * e) * k};
    auto mul = [&](const Vec3& v) {
        return Vec3{inv[0] * v.x + inv[1] * v.y + inv[2] * v.z, inv[3] * v.x + inv[4] * v.y + inv[5] * v.z,
                    inv[6] * v.x + inv[7] * v.y + inv[8] * v.z};
    };
    mo = mul(o - Vec3{M.m[12], M.m[13], M.m[14]});
    md = mul(d);
    return true;
}

// Slab test: the entry parameter of the ray into the box (0 when it starts inside), < 0 = missed.
float rayBox(const Vec3& o, const Vec3& d, const Vec3& lo, const Vec3& hi) {
    if (lo.x > hi.x) return -1;
    float t0 = 0, t1 = 1e30f;
    const float os[3] = {o.x, o.y, o.z}, ds[3] = {d.x, d.y, d.z};
    const float los[3] = {lo.x, lo.y, lo.z}, his[3] = {hi.x, hi.y, hi.z};
    for (int k = 0; k < 3; ++k) {
        if (std::abs(ds[k]) < 1e-12f) {
            if (os[k] < los[k] || os[k] > his[k]) return -1;
            continue;
        }
        float ta = (los[k] - os[k]) / ds[k], tb = (his[k] - os[k]) / ds[k];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
        if (t0 > t1) return -1;
    }
    return t0;
}

// Nearest hit of the ray on triangles [first, first + count) of a triangle list (both faces;
// Moller-Trumbore), < 0 = none.
float rayTris(const Vec3& o, const Vec3& d, const formats::MeshPart& part, std::size_t first, std::size_t count) {
    float best = -1;
    const std::size_t end = std::min(part.corners() / 3, first + count);
    for (std::size_t t = first * 3; t / 3 < end; t += 3) {
        const float* pa = part.pos(t);
        const float* pb = part.pos(t + 1);
        const float* pc = part.pos(t + 2);
        const Vec3 a{pa[0], pa[1], pa[2]};
        const Vec3 e1 = Vec3{pb[0], pb[1], pb[2]} - a, e2 = Vec3{pc[0], pc[1], pc[2]} - a;
        const Vec3 p = cross(d, e2);
        const float det = dot(e1, p);
        if (std::abs(det) < 1e-9f) continue;
        const float inv = 1.0f / det;
        const Vec3 s = o - a;
        const float u = dot(s, p) * inv;
        if (u < 0 || u > 1) continue;
        const Vec3 q = cross(s, e1);
        const float v = dot(d, q) * inv;
        if (v < 0 || u + v > 1) continue;
        const float hit = dot(e2, q) * inv;
        if (hit > 0 && (best < 0 || hit < best)) best = hit;
    }
    return best;
}

void growBox(const formats::MeshPart& part, Vec3& lo, Vec3& hi) {
    for (std::size_t i = 0; i < part.corners(); ++i) {
        const float* v = part.pos(i);
        lo = Vec3{std::min(lo.x, v[0]), std::min(lo.y, v[1]), std::min(lo.z, v[2])};
        hi = Vec3{std::max(hi.x, v[0]), std::max(hi.y, v[1]), std::max(hi.z, v[2])};
    }
}
}  // namespace

const ModelRenderer::PickBox& ModelRenderer::pickBox(int mi) const {
    if (pickBoxes_.size() <= std::size_t(mi)) pickBoxes_.resize(std::size_t(mi) + 1);
    PickBox& pb = pickBoxes_[std::size_t(mi)];
    if (pb.built) return pb;
    pb.built = true;
    const formats::Model3D& m = models_[std::size_t(mi)];
    growBox(m.body, pb.bodyLo, pb.bodyHi);
    growBox(m.turret, pb.turretLo, pb.turretHi);
    growBox(m.house, m.houseOnTurret && !m.turret.empty() ? pb.turretLo : pb.bodyLo,
            m.houseOnTurret && !m.turret.empty() ? pb.turretHi : pb.bodyHi);
    constexpr std::uint32_t kRun = 32;
    const formats::MeshPart* parts[3] = {&m.body, &m.house, &m.turret};
    for (std::uint8_t k = 0; k < 3; ++k) {
        const std::uint32_t n = std::uint32_t(parts[k]->corners() / 3);
        for (std::uint32_t f = 0; f < n; f += kRun) {
            PickBox::Run r;
            r.part = k;
            r.first = f;
            r.count = std::min(kRun, n - f);
            r.lo = Vec3{1e30f, 1e30f, 1e30f};
            r.hi = Vec3{-1e30f, -1e30f, -1e30f};
            for (std::uint32_t v = f * 3; v < (f + r.count) * 3; ++v) {
                const float* q = parts[k]->pos(v);
                r.lo = Vec3{std::min(r.lo.x, q[0]), std::min(r.lo.y, q[1]), std::min(r.lo.z, q[2])};
                r.hi = Vec3{std::max(r.hi.x, q[0]), std::max(r.hi.y, q[1]), std::max(r.hi.z, q[2])};
            }
            pb.runs.push_back(r);
        }
    }
    return pb;
}

// A building model: the exact triangles (rest pose) through this frame's body / turret placement.
float ModelRenderer::rayBuilding(const game::World& w, const Terrain& terr, int side, int building, const Vec3& o,
                                 const Vec3& d) const {
    if (!active() || side < 0 || side >= int(w.sides().size())) return -1;
    const auto& sd = w.sides()[std::size_t(side)];
    if (building < 0 || building >= int(sd.buildings.size())) return -1;
    const game::Building& b = sd.buildings[std::size_t(building)];
    Mat4 body, turret;
    float groundY = 0;
    if (!buildingPlacement(terr, b, body, turret, groundY)) return -1;
    const int mi = buildingModel_[std::size_t(b.type)];
    const formats::Model3D& m = models_[std::size_t(mi)];
    const PickBox& pb = pickBox(mi);
    const bool houseTurret = m.houseOnTurret && !m.turret.empty();
    float best = -1;
    auto take = [&](float t) {
        if (t > 0 && (best < 0 || t < best)) best = t;
    };
    const formats::MeshPart* parts[3] = {&m.body, &m.house, &m.turret};
    // Pass 0: the parts drawn with the body matrix, pass 1: with the turret matrix.
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1 && m.turret.empty()) break;
        Vec3 mo, md;
        if (!rayToModel(pass == 0 ? body : turret, o, d, mo, md)) continue;
        if (rayBox(mo, md, pass == 0 ? pb.bodyLo : pb.turretLo, pass == 0 ? pb.bodyHi : pb.turretHi) < 0) continue;
        for (const auto& r : pb.runs) {
            const bool onTurret = r.part == 2 || (r.part == 1 && houseTurret);
            if (onTurret != (pass == 1)) continue;
            const float tb = rayBox(mo, md, r.lo, r.hi);
            if (tb < 0 || (best >= 0 && tb > best)) continue;
            take(rayTris(mo, md, *parts[r.part], r.first, r.count));
        }
    }
    return best;
}

// A unit model: its box (body + turret) through this frame's placement (animated poses move the
// mesh, so the box is the forgiving, stable target for small moving objects).
float ModelRenderer::rayUnit(const game::World& w, const Terrain& terr, int side, int unit, const Vec3& o,
                             const Vec3& d) const {
    if (!active() || side < 0 || side >= int(w.sides().size())) return -1;
    const auto& sd = w.sides()[std::size_t(side)];
    if (unit < 0 || unit >= int(sd.units.size())) return -1;
    const game::Unit& u = sd.units[std::size_t(unit)];
    if (!hasUnitModel(u.type)) return -1;
    // As collect(): ground units at their height, flyers (0x140) at the low byte of it.
    const bool flying = (u.flags & 0x200140) != 0;
    if (flying && (!(u.flags & 0x140) || (u.flags & 0x200000))) return -1;
    const float height = flying ? float(game::fixToPixel(u.posZ) & 0xff) : float(game::fixToPixel(u.posZ));
    Mat4 body, turret, tilt;
    Vec3 at;
    if (!unitPlacement(terr, w, u, u.type, height, flying, body, turret, tilt, at)) return -1;
    const PickBox& pb = pickBox(unitModel_[std::size_t(u.type)]);
    float best = -1;
    Vec3 mo, md;
    if (rayToModel(body, o, d, mo, md)) best = rayBox(mo, md, pb.bodyLo, pb.bodyHi);
    if (rayToModel(turret, o, d, mo, md))
        if (const float t = rayBox(mo, md, pb.turretLo, pb.turretHi); t >= 0 && (best < 0 || t < best)) best = t;
    return best;
}

// Anchor points in world space (docs/3d-models.md "Anchors"): the model's fx_* points through the
// object's body / turret transform this frame.
bool ModelRenderer::buildingAnchors(const game::World& w, const Terrain& terr, int side, int building,
                                    std::string_view prefix, std::vector<AnchorWorld>& out) const {
    out.clear();
    if (!active() || side < 0 || side >= int(w.sides().size())) return false;
    const auto& sd = w.sides()[std::size_t(side)];
    if (building < 0 || building >= int(sd.buildings.size())) return false;
    const game::Building& b = sd.buildings[std::size_t(building)];
    Mat4 body, turret;
    float groundY = 0;
    if (!buildingPlacement(terr, b, body, turret, groundY)) return false;
    const formats::Model3D& m = models_[std::size_t(buildingModel_[std::size_t(b.type)])];
    for (const auto& a : m.anchors)
        if (a.name.compare(0, prefix.size(), prefix) == 0) {
            const Vec4 p = (a.onTurret ? turret : body) * Vec4{a.pos[0], a.pos[1], a.pos[2], 1};
            out.push_back(AnchorWorld{Vec3{p.x, p.y, p.z}, a.size});
        }
    return !out.empty();
}

bool ModelRenderer::unitAnchors(const game::World& w, const Terrain& terr, int side, int unit, std::string_view prefix,
                                std::vector<AnchorWorld>& out) const {
    out.clear();
    if (!active() || side < 0 || side >= int(w.sides().size())) return false;
    const auto& sd = w.sides()[std::size_t(side)];
    if (unit < 0 || unit >= int(sd.units.size())) return false;
    const game::Unit& u = sd.units[std::size_t(unit)];
    if (!u.alive) return false;
    const bool flying = (u.flags & 0x140) != 0;
    const float h = flying ? float(game::fixToPixel(u.posZ) & 0xff) : float(game::fixToPixel(u.posZ));
    Mat4 body, turret, tilt;
    Vec3 at;
    if (!unitPlacement(terr, w, u, u.type, h, flying, body, turret, tilt, at)) return false;
    const formats::Model3D& m = models_[std::size_t(unitModel_[std::size_t(u.type)])];
    for (const auto& a : m.anchors)
        if (a.name.compare(0, prefix.size(), prefix) == 0) {
            const Mat4& M = a.onTurret ? turret : body;
            const Vec4 p = M * Vec4{a.pos[0], a.pos[1], a.pos[2], 1};
            const Vec4 f = M * Vec4{0, 0, -1, 0};  // the model faces -z (facing 0 = north)
            out.push_back(AnchorWorld{Vec3{p.x, p.y, p.z}, a.size, normalize(Vec3{f.x, f.y, f.z})});
        }
    return !out.empty();
}

void ModelRenderer::collect(const ModelFrame& f) {
    const game::World& w = *f.world;
    auto hidden = [&](int cx, int cy) {
        if (!w.inBounds(cx, cy)) return true;
        return w.outsideSight(cx, cy) || (f.shroudOn && (w.cell(cx, cy).shroud & 0xF) == 1);
    };
    // Buildings with walkable cells (docs/3d-models.md "Walkable cells"): their draws, for the
    // units standing on those cells below.
    struct WalkBuilding {
        int tileX, tileY;
        std::uint32_t mask;
        std::size_t draw;
    };
    std::vector<WalkBuilding> walkers;
    tickFrac_ = float(f.time * 20.0 - double(w.gameTicks()));  // (buildupProgress clamps it)
    tickClock_ += std::clamp(double(f.frameDt), 0.0, 0.1);
    if (w.gameTicks() != tickSeen_) {
        if (tickSeen_ != 0xFFFFFFFFu && w.gameTicks() == tickSeen_ + 1 && tickClock_ > tickStart_)
            tickPeriod_ += (std::clamp(tickClock_ - tickStart_, 0.005, 0.2) - tickPeriod_) * 0.2;
        tickSeen_ = w.gameTicks();
        tickStart_ = tickClock_;
    }
    smoothTickFrac_ = float(std::clamp((tickClock_ - tickStart_) / tickPeriod_, 0.0, 1.0));
    updateSettled(w);
    lifeFrame(f);
    const bool life = f.buildingLife && !lifeOff_;
    // Buildings.
    for (std::size_t si = 0; si < w.sides().size(); ++si) {
        const auto& side = w.sides()[si];
        for (int bi = side.firstBuilding; bi >= 0; bi = side.nextObject(bi)) {
            const auto& b = side.buildings[std::size_t(bi)];
            if (!b.alive || b.type < 0 || b.type >= int(buildingModel_.size())) continue;
            const int mi = buildingModel_[std::size_t(b.type)];
            if (mi < 0 || mi >= int(gpu_.size())) continue;
            const auto& t = t_.bin.buildings[b.type];
            const int fw = std::max(1, int(t.artWidth) / 32), fh = std::max(1, int(t.artHeight) / 32);
            bool vis = false;
            for (int y = 0; y < fh && !vis; ++y)
                for (int x = 0; x < fw && !vis; ++x) vis = !hidden(b.tileX + x, b.tileY + y);
            if (!vis) continue;
            const GpuModel& g = gpu_[std::size_t(mi)];
            Draw d;
            float groundY = 0;
            if (!buildingPlacement(*f.terrain, b, d.bodyM, d.turretM, groundY)) continue;
            float sxp, syp;
            if (!f.camera->project(Vec3{d.bodyM.m[12], groundY, d.bodyM.m[14]}, sxp, syp)) continue;
            const float margin = 600;
            if (sxp < -margin || syp < -margin || sxp > f.camera->viewW() + margin || syp > f.camera->viewH() + margin) continue;
            d.model = mi;
            d.flash = (b.flicker & 2) ? 0.43f : 0.0f;
            d.shadowM = translate(d.bodyM.m[12], groundY + 0.6f, d.bodyM.m[14]);
            d.plane[3] = groundY;
            d.dustBand = std::clamp(0.15f * g.top, 3.0f, 12.0f);  // Realistic grade: sand drifted against the walls
            d.turret = g.turret.count > 0;
            if (g.emissive)  // thin strips: a bit more
                d.emit = 1.6f * render::buildingGlow(w, t_, int(si), bi, f.lamps, f.time, true,
                                                     std::size_t(mi) < glowBlink_.size() ? glowBlink_[std::size_t(mi)] : 0);
            // Build-up / selling: a plane rising from the foundation (the flat parts up to 1.5 px stand
            // from the start) to the top of the model. Drop-in: buildingPlacement lifted / squashed the
            // matrices, model_vs unfolds the height bands; the lamps / emission fade in at the end.
            if (const float pa = assembleProgress(int(si), bi, b); pa >= 0 || pa == -2.0f) {
                // Assemble (render/building_assemble.hpp): model_vs moves the parts (skin.w = 1 + p); a
                // settled building (mission start, a save) stands finished.
                if (pa >= 0) {
                    d.unfold[1] = std::max(g.top, 2.0f);
                    d.unfold[2] = 1.0f + pa;
                    d.emit *= render::assembleLight(pa);
                }
            } else if (const float p = dropInProgress(b); p >= 0) {
                const render::DropInPose dp = render::dropInPose(p, render::dropInFromGround(t), std::max(g.top, 2.0f));
                d.unfold[0] = 1.0f + dp.unfold;
                d.unfold[1] = std::max(g.top, 2.0f);
                d.emit *= dp.light;
            } else if (const float p2 = render::buildupProgress(t_, b, tickFrac_); p2 >= 0) {
                const float p = p2;
                d.build[0] = groundY + 0.75f + 1.5f + p * (std::max(g.top, 2.0f) - 1.5f + 0.5f);
                d.build[1] = 4.0f * std::clamp(std::min(p, 1.0f - p) * 12.0f, 0.0f, 1.0f) + 0.001f;
                d.build[2] = float(std::fmod(f.time * 6.0, 3.0));
                d.buildK = std::max(p, 0.02f);
            }
            // A destroyed building (docs/3d-mode.md "Building death"): the original draws it whole for its 30-tick
            // death and removes it on the last one - with the explosions gone that is a whole model and its shadow
            // popping out of the frame. Here it chars, then crumbles and sinks into its footprint over the death
            // timer (the vehicle hulks' shader), so the last drawn frame is already empty. Render only.
            // (deadTimer 0 / 1 are also the sold / removed ones: only a building seen dying from >= 2 goes on.)
            if (dying_.size() < w.sides().size() * 1000) dying_.assign(w.sides().size() * 1000, 0);
            std::uint8_t& dyingFlag = dying_[si * 1000 + std::size_t(bi)];
            if (b.state != 17) dyingFlag = 0;
            else if (b.deadTimer >= 2 && b.deadTimer <= 30) dyingFlag = 1;
            if (life && dyingFlag && b.state == 17 && !deathFadeOff()) {
                const float prog = std::clamp(1.0f - (float(b.deadTimer) + 1.0f - smoothTickFrac_) / 31.0f, 0.0f, 1.0f);
                const auto sstep = [](float a, float c, float x) {
                    const float k = std::clamp((x - a) / (c - a), 0.0f, 1.0f);
                    return k * k * (3 - 2 * k);
                };
                const float dissolve = sstep(0.4f, 0.95f, prog);
                if (prog >= 0.95f) continue;  // nothing left of it
                d.wreck[0] = sstep(0.0f, 0.4f, prog);
                d.wreck[1] = dissolve > 0.0f ? -dissolve : 0.7f * (1.0f - prog);
                const Mat4 sink = squashAbove(groundY, 1.0f - 0.9f * sstep(0.35f, 0.95f, prog));  // sinks into its footprint
                d.bodyM = sink * d.bodyM;
                d.turretM = sink * d.turretM;
                if (dissolve > 0.55f) d.alpha = 0.999f;  // (mostly crumbled: out of the shadow casters, like a hulk)
                d.emit *= 1.0f - sstep(0.0f, 0.5f, prog);
            }
            // Building life (docs/3d-mode.md "Building life"; models_life.cpp): spinning parts by node name (a dish
            // replaces the original animation's stepped pose), the idle turret's scan.
            const bool lifeDish = life && std::size_t(mi) < life_.size() && life_[std::size_t(mi)].dish;
            if (const int pose = lifeDish ? -1 : buildingPose(w, b, mi); pose >= 0) {  // animation frame / silo level
                d.palette = paletteFor(mi, anim_[std::size_t(mi)].poseAnim, float(pose) / kPoseFps);
                if (std::size_t(pose) < g.bodyPoses.size() && g.bodyPoses[std::size_t(pose)].count) d.bodyPose = pose;
            }
            if (life) {
                const bool turns = d.turret && (t.barrelArt >= 0 || t.actLikeTurret);
                const bool building = (b.flags & 0x6) || d.unfold[0] > 0 || d.unfold[2] > 0 || d.build[1] > 0;
                float off = 0;
                const int pal = buildingLife(w, int(si), bi, b, mi, building, turns, off);
                if (pal >= 0 && d.palette < 0) d.palette = pal;
                if (off != 0) {
                    const formats::Model3D& m = models_[std::size_t(mi)];
                    d.turretM = d.bodyM * translate(m.turretPivot[0], m.turretPivot[1], m.turretPivot[2]) *
                                yawM(facingAngle(b.facing) + off) *
                                translate(-m.turretPivot[0], -m.turretPivot[1], -m.turretPivot[2]);
                }
            }
            const formats::Rgba c = colours_[std::size_t(std::clamp(render::sideColour(w, side.id), 0, formats::kColourRows - 1))][8];
            d.house[0] = float(c & 0xFF) / 255.0f;
            d.house[1] = float((c >> 8) & 0xFF) / 255.0f;
            d.house[2] = float((c >> 16) & 0xFF) / 255.0f;
            d.lod = d.bodyPose < 0 && smallOnScreen(f, g, Vec3{d.bodyM.m[12], groundY, d.bodyM.m[14]});
            if (walkPipe_)
                if (const std::uint32_t m = walkMask(b.type); m) {
                    d.walk[0] = float(b.tileX * 32);
                    d.walk[1] = float(b.tileY * 32);
                    d.walk[2] = float(m);
                    d.walk[3] = groundY + 1.25f;  // its floor (lifted 0.75 px) stays an ordinary part
                    walkers.push_back({b.tileX, b.tileY, m, draws_.size()});
                }
            draws_.push_back(d);
        }
    }
    // A ground unit on (or reaching 8 px into) a walkable cell of a building model gets that
    // building's stencil reference (1..255, given in the order met); the building draws its parts
    // over its walkable cells after the units, except where such a unit of its own is in front.
    int nextRef = 1;
    auto walkOn = [&](std::size_t unitDraw, float gx, float gy) {
        if (walkers.empty() || unitDraw >= draws_.size()) return;
        constexpr float r = 8;
        for (const float ox : {0.0f, -r, r})
            for (const float oy : {0.0f, -r, r}) {
                const int cx = int(std::floor((gx + ox) / 32)), cy = int(std::floor((gy + oy) / 32));
                for (const WalkBuilding& wb : walkers) {
                    const int dx = cx - wb.tileX, dy = cy - wb.tileY;
                    if (dx < 0 || dy < 0 || dx > 3 || dy > 3 || !(wb.mask & (1u << (dy * 4 + dx)))) continue;
                    Draw& bd = draws_[wb.draw];
                    if (bd.walkRef == 0) {
                        if (nextRef > 255) return;
                        bd.walkRef = nextRef++;
                    }
                    draws_[unitDraw].walkRef = bd.walkRef;
                    return;
                }
            }
    };
    updateFlyers(f, w);  // (flyer motion: before any draw, so a carried unit hangs from this frame's carrier)
    // One flyer (a world unit or a render-only ghost, FlyerGhosts): drawn faded by the shroud / the storm beyond the map.
    auto drawFlyer = [&](std::size_t si, const game::Side& side, const game::Unit& u) {
        const float gx = float(game::fixToPixel(u.posX)), gy = float(game::fixToPixel(u.posY));
        // Flyers over a shrouded cell (or outside the map: arriving carryalls / frigates) are not drawn -
        // the ground point under them decides, as in 2D and Renderer3D::addFlyers. (Without this, enemy
        // carryalls / ornithopters showed as dark silhouettes over the black shroud.)
        float hx = gx, hy = gy;  // (the Death Hand: where it is drawn, render/death_hand_flight.hpp)
        if (render::DeathHandLeg leg; render::deathHandLeg(w, u, leg)) {
            float dh = 0;
            render::deathHandPoint(leg, gx, gy, 0, hx, hy, dh);
        }
        // At the edge of the shroud a flyer fades in / out with the mask's darkness under its ground
        // point instead of popping on / off at the cell border (SoftShroud::flyerFade: gone where the
        // cell is shrouded, fully there once the ground under it is a third lit; its lamps fade
        // with it, Renderer3D::addLampFlares). Its colour: model_fs, Draw::air.
        // Beyond the map with the storm over the world there (storm-v5): the storm's density at its ground point
        // fades it (flyerFadeBeyond), over the terrain 3D shows there, instead of culling it at the edge.
        if (w.outsideSight(int(std::floor(hx / 32)), int(std::floor(hy / 32)))) return;
        const bool beyondMap = f.stormBeyond && f.shroudField && !w.inBounds(int(std::floor(hx / 32)), int(std::floor(hy / 32)));
        // (smoke3: with the soft mask its own fade decides - it is 0 over every fully shrouded cell; the cell test flipped at
        // cell borders. Without a mask: the cell test.)
        const bool shrouded = beyondMap ? false : hidden(int(std::floor(hx / 32)), int(std::floor(hy / 32)));
        float fade = beyondMap                     ? f.shroudField->flyerFadeBeyond(hx, hy, f.mapW, f.mapH)
                     : f.shroudOn && f.shroudField ? f.shroudField->flyerFade(hx, hy)
                     : shrouded                    ? 0.0f
                                                   : 1.0f;
        // The shader paints a flyer with the mask where the view ray through it meets the ground (model_fs, light.w 2:
        // the ground it is seen against), not the one straight below it: a craft below the lit ground's edge as seen
        // from the camera was drawn solid black over the storm, with its shadow on the lit sand. Its fade takes the mask
        // there too, so craft and shadow are gone together wherever the craft is not seen.
        if (fade > 0.0f && f.shroudOn && f.shroudField && f.camera) {
            const float gh = f.terrain->height(hx, hy), wy = flyerGround(*f.terrain, u) + flyerAltitude(u);
            const float dy = f.eye.y - wy;
            if (dy > 1.0f && wy > gh) {
                const float k = (wy - gh) / dy;
                const float rx = hx + (hx - f.eye.x) * k, ry = hy + (hy - f.eye.z) * k;
                fade = std::min(fade, f.stormBeyond ? f.shroudField->flyerFadeBeyond(rx, ry, f.mapW, f.mapH) : f.shroudField->flyerFade(rx, ry));
            }
        }
        // A flyer's shadow shows only to the degree the craft itself is visible (owner 2026-11-27: the shadow of a craft
        // hidden in the storm / over the shroud lay on visible sand, and would give an enemy aircraft away). Gone or
        // mostly faded (fade < kShadowFade): neither craft nor shadow caster is drawn - ghosts and cargo included, all
        // of this flyer's draws go. Mostly there: the shadow stays at full strength from a full copy of each draw
        // (Draw::shadowOnly) while the body is still faded; the shadow map has no per-caster strength, so the
        // shadow comes in over the last part of the fade. (Beyond the map the fade is the storm's, draws below alpha 1
        // cast nothing: shadow and craft fade out together.)
        // (smoke3: a world flyer's fade eases over time - in ~0.35 s, out ~0.25 s - so it sinks into the storm / comes out of
        // it smoothly instead of popping as its ground point crosses cells; the shadow switches with hysteresis: on above
        // 0.75, off below 0.45, never on and off again while the craft hovers at the edge)
        bool shadowOn = fade >= 0.6f;
        const float rawFade = fade;
        const game::Unit* base = side.units.data();
        if (&u >= base && &u < base + side.units.size()) {
            const std::uint32_t key = std::uint32_t(si) << 16 | std::uint32_t(&u - base);
            FlyerFadeState& st = flyerFades_[key];
            const float now = float(f.time);
            const float dt = std::clamp(now - st.t, 0.0f, 0.25f);
            const bool fresh = st.t <= 0.0f || now - st.t > 1.0f || now < st.t;
            st.v = fresh ? fade : fade + (st.v - fade) * std::exp(-dt / (fade > st.v ? 0.35f : 0.25f));
            if (std::fabs(st.v - fade) < 0.004f) st.v = fade;
            st.t = now;
            fade = st.v;
            st.shadow = fresh ? fade >= 0.6f : st.shadow ? fade > 0.45f : fade >= 0.75f;
            shadowOn = st.shadow;
            // (D2K_FLYER_FADE_LOG=file, checks only: per frame and flyer the old rule's fade - the cell test -, the raw mask
            // fade, the eased fade and the shadow)
            static FILE* fl = [] {
                const char* e = std::getenv("D2K_FLYER_FADE_LOG");
                return e && *e ? std::fopen(e, "w") : nullptr;
            }();
            if (fl)
                std::fprintf(fl, "%.4f,%u,%d,%.4f,%.4f,%d\n", double(now), unsigned(key), shrouded ? 1 : 0, double(rawFade), double(fade),
                             st.shadow ? 1 : 0);
        }
        if (beyondMap && fade <= 0.0f) return;
        if (!beyondMap && fade <= 0.0f) return;  // (shrouded / dark: not drawn at all, so its shadow does not show it)
        flyerFade_ = fade > 0 ? fade : 1.0f;
        const std::size_t firstDraw = draws_.size();
        struct ShadowOnly {
            std::vector<Draw>& v;
            std::size_t n;
            float fade;
            bool on;
            ~ShadowOnly() {
                if (fade >= 1) return;
                const std::size_t end = v.size();
                if (!on) return;  // (the faded body casts nothing: its draws have alpha < 1)
                for (std::size_t k = n; k < end; ++k) {
                    if (v[k].ghost) continue;
                    Draw sd = v[k];
                    sd.alpha = std::min(1.0f, sd.alpha / fade);
                    sd.shadowOnly = true;
                    v.push_back(sd);
                }
            }
        } shadowOnly{draws_, firstDraw, beyondMap ? 1.0f : fade, shadowOn};
        const float h = flyerAltitude(u);
        addUnit(f, w, int(si), u, u.type, h, true);
        if (u.flags & 0x20000000) {
            const auto& dl = side.deliveries[std::size_t(u.lastMoved % 10)];
            const int cargo = dl.units[0];
            if (cargo < 0xfe) addUnit(f, w, int(si), u, cargo, h - 10.0f, true);
        }
        flyerFade_ = 1;
    };
    // Ground units, flyers (+ a delivery carryall's cargo) at their height (Renderer3D's rules).
    for (std::size_t si = 0; si < w.sides().size(); ++si) {
        const auto& side = w.sides()[si];
        for (int ui = side.firstUnit; ui >= 0; ui = side.nextObject(ui)) {
            const auto& u = side.units[std::size_t(ui)];
            if (!u.alive) continue;
            // Vehicle wrecks: a dying vehicle a hulk was made of gives the hulk its drawn pose (once); the hulk
            // is drawn in its place.
            if (wrecks_ && u.state == game::UnitState::Dead)
                if (Wrecks::Hulk* h = wrecks_->owner(int(si), ui)) {
                    if (!h->posed) poseWreck(f, w, *h, &u);
                    continue;
                }
            const float gx = float(game::fixToPixel(u.posX)), gy = float(game::fixToPixel(u.posY));
            if (!(u.flags & 0x200140)) {
                if (hidden(int(std::floor(gx / 32)), int(std::floor(gy / 32))) || render::fxHideUnits()) continue;
                const std::size_t n = draws_.size();
                addUnit(f, w, int(si), u, u.type, float(game::fixToPixel(u.posZ)), false);
                if (draws_.size() > n) walkOn(n, gx, gy);
            } else if ((u.flags & 0x140) && !(u.flags & 0x200000)) {
                drawFlyer(si, side, u);
            }
        }
    }
    if (f.ghosts)
        for (const game::Unit& g : f.ghosts->units())
            if (g.side >= 0 && g.side < int(w.sides().size())) drawFlyer(std::size_t(g.side), w.sides()[std::size_t(g.side)], g);
    if (wrecks_ && wrecks_->any()) addWrecks(f);
    if (hasCrateModel()) addCrates(f);
}

void ModelRenderer::addCrates(const ModelFrame& f) {
    const game::World& w = *f.world;
    // The four crate art images' colours: teal, red, green, purple (the HOUSE parts: lid panel).
    static const float kTint[4][3] = {{0.20f, 0.66f, 0.70f}, {0.85f, 0.24f, 0.20f}, {0.50f, 0.68f, 0.26f}, {0.68f, 0.30f, 0.74f}};
    for (const auto& c : w.crates()) {
        if (!c.active || !crateHasModel(c.type, c.image) || !w.inBounds(c.x, c.y)) continue;
        if (f.shroudOn && (w.cell(c.x, c.y).shroud & 0xF) == 1) continue;
        const float x = float(c.x * 32 + 16), z = float(c.y * 32 + 16);
        float sx, sy;
        if (!f.camera->project(Vec3{x, 0, z}, sx, sy)) continue;
        const float margin = 200;
        if (sx < -margin || sy < -margin || sx > f.camera->viewW() + margin || sy > f.camera->viewH() + margin) continue;
        const float gy = f.terrain->height(x, z);
        const std::uint32_t h = std::uint32_t(c.x) * 73856093u ^ std::uint32_t(c.y) * 19349663u;
        const float yaw = (float(h % 1000) / 1000.0f - 0.5f) * 0.5f;  // +-14 degrees, the same every frame
        const float phase = float((h >> 10) % 628) / 100.0f;
        const float bob = 1.6f + 1.1f * std::sin(float(double(SDL_GetTicks()) * 0.001) * 2.2f + phase);  // px above the ground
        Draw d;
        d.model = crateModel_;
        d.bodyM = translate(x, gy + bob, z) * yawM(yaw);
        d.turretM = d.bodyM;
        d.shadowM = translate(x, gy + 0.6f, z) * yawM(yaw);
        d.plane[3] = gy;
        const float* t = kTint[std::clamp(int(c.image), 0, 3)];
        d.house[0] = t[0], d.house[1] = t[1], d.house[2] = t[2];
        d.dustBand = 0;
        d.lod = false;
        draws_.push_back(d);
    }
}

// Vehicle wrecks (render3d/wrecks.hpp): the pose of a hulk - the dying unit's as it was drawn (Smooth driving's /
// the Modern effects' eased facings, the hull's lean), or, for a unit that left the pool before it was seen, the
// simulation's facings on the ground where it died.
void ModelRenderer::poseWreck(const ModelFrame& f, const game::World& w, Wrecks::Hulk& h, const game::Unit* u) {
    h.posed = true;
    const int mi = h.type >= 0 && h.type < int(unitModel_.size()) ? unitModel_[std::size_t(h.type)] : -1;
    if (mi < 0 || mi >= int(models_.size()) || mi >= int(gpu_.size())) {
        h.life = 0;  // no model: no hulk (its sprite's death stays the effects')
        return;
    }
    const formats::Model3D& m = models_[std::size_t(mi)];
    Mat4 tilt;
    Vec3 at;
    // The turret's pose on the body (a crashing flyer's cargo keeps its turret on).
    float bodyF = float(h.facing), turretF = float(t_.bin.units[h.type].barrelArt >= 0 ? h.turretFacing : h.facing);
    if (u && u->type == h.type) drawnFacing(*u, h.type, bodyF, turretF);
    h.turretRel = translate(m.turretPivot[0], m.turretPivot[1], m.turretPivot[2]) * yawM(facingAngle(turretF - bodyF)) *
                  translate(-m.turretPivot[0], -m.turretPivot[1], -m.turretPivot[2]);
    if (h.crash) {
        // Aircraft crashes: the flyer (or the unit under a carryall) as it was drawn in the air - its place
        // (motion smoothing, the flight ground) and its pose (the wing beat stops where it was). A delivery's
        // cargo is no unit: it hangs where the simulation has its carrier.
        if (u && u->type == h.type && unitPlacement(*f.terrain, w, *u, h.type, float(game::fixToPixel(u->posZ) & 0xff), true, h.body, h.turretM, tilt, at)) {
            h.from = at;
            if (const UnitPose p = unitPose(*u, h.type, mi); p.anim >= 0 || p.bodyPose >= 0) {
                h.poseAnim = p.anim;
                h.poseTime = p.time;
                h.bodyPose = p.bodyPose;
            }
        } else {
            h.body = translate(h.from.x, h.from.y, h.from.z) * yawM(facingAngle(bodyF));
        }
        h.to.y = std::min(h.to.y, h.from.y);
    } else if (!u || !unitPlacement(*f.terrain, w, *u, h.type, 0, false, h.body, h.turretM, tilt, at)) {
        const float e = 8, gy = f.terrain->height(h.x, h.y);
        const Vec3 n = normalize(Vec3{f.terrain->height(h.x - e, h.y) - f.terrain->height(h.x + e, h.y), 2 * e,
                                      f.terrain->height(h.x, h.y - e) - f.terrain->height(h.x, h.y + e)});
        h.body = translate(h.x, gy, h.y) * tiltTo(n) * yawM(facingAngle(h.facing));
        const bool barrel = t_.bin.units[h.type].barrelArt >= 0;
        h.turretM = h.body * translate(m.turretPivot[0], m.turretPivot[1], m.turretPivot[2]) *
                    yawM(facingAngle((barrel ? h.turretFacing : h.facing) - h.facing)) *
                    translate(-m.turretPivot[0], -m.turretPivot[1], -m.turretPivot[2]);
    }
    const Vec4 pv = h.body * Vec4{m.turretPivot[0], m.turretPivot[1], m.turretPivot[2], 1.0f};
    h.pivot = Vec3{pv.x, pv.y, pv.z};
    h.pivotY = m.turretPivot[1];
    h.top = std::max(4.0f, gpu_[std::size_t(mi)].top);
    h.turret = !h.crash && gpu_[std::size_t(mi)].turret.count > 0;  // (a crash: no turret pop)
    const int house = render::sideColour(w, std::clamp(h.side, 0, int(w.sides().size()) - 1));
    const formats::Rgba c = colours_[std::size_t(std::clamp(house, 0, formats::kColourRows - 1))][8];
    h.house[0] = float(c & 0xFF) / 255.0f;
    h.house[1] = float((c >> 8) & 0xFF) / 255.0f;
    h.house[2] = float((c >> 16) & 0xFF) / 255.0f;
}

void ModelRenderer::addWrecks(const ModelFrame& f) {
    const game::World& w = *f.world;
    for (Wrecks::Hulk& h : wrecks_->hulks()) {
        if (!h.used) continue;
        if (!h.posed) poseWreck(f, w, h, nullptr);  // (its unit is gone already)
        const int mi = h.type >= 0 && h.type < int(unitModel_.size()) ? unitModel_[std::size_t(h.type)] : -1;
        if (mi < 0 || mi >= int(gpu_.size()) || h.life <= 0) continue;
        if (f.shroudOn && w.inBounds(int(h.x) >> 5, int(h.y) >> 5) && (w.cell(int(h.x) >> 5, int(h.y) >> 5).shroud & 0xF) == 1) continue;
        const Wrecks::Pose p = Wrecks::pose(h);
        const Vec3 at = h.crash ? p.pos : Vec3{h.body.m[12], h.body.m[13], h.body.m[14]};
        float sx, sy;
        if (!f.camera->project(at, sx, sy)) continue;
        const float margin = 400;
        if (sx < -margin || sy < -margin || sx > f.camera->viewW() + margin || sy > f.camera->viewH() + margin) continue;
        const GpuModel& g = gpu_[std::size_t(mi)];
        if (h.crash) {
            // Aircraft crashes: falling out of control (spinning about the vertical, rolling / pitching about the
            // hull's middle), then lying askew on the ground where it came down. One draw: nothing comes off.
            if (p.dissolve >= 0.999f) continue;
            Draw d;
            d.model = mi;
            d.turret = g.turret.count > 0;
            Mat4 rot = h.body;
            rot.m[12] = rot.m[13] = rot.m[14] = 0;
            Mat4 tilt;
            const float ground = f.terrain->height(at.x, at.z);
            if (!p.air) {
                const float e = 8;
                tilt = tiltTo(normalize(Vec3{f.terrain->height(at.x - e, at.z) - f.terrain->height(at.x + e, at.z), 2 * e,
                                             f.terrain->height(at.x, at.z - e) - f.terrain->height(at.x, at.z + e)}));
            }
            d.bodyM = translate(at.x, at.y + p.lift, at.z) * tilt * yawM(p.spin) * rot * translate(0, p.centre, 0) * rollM(p.roll) *
                      pitchM(p.pitch) * translate(0, -p.centre, 0);
            d.turretM = d.bodyM * h.turretRel;
            d.shadowM = translate(at.x, ground + 0.6f, at.z);
            d.plane[3] = ground;
            std::memcpy(d.house, h.house, sizeof d.house);
            d.wreck[0] = p.charK;
            d.wreck[1] = p.dissolve > 0 ? -p.dissolve : p.ember;
            if (h.poseAnim >= 0 || h.bodyPose >= 0) {
                d.palette = paletteFor(mi, h.poseAnim, h.poseTime);
                if (h.bodyPose >= 0 && std::size_t(h.bodyPose) < g.bodyPoses.size() && g.bodyPoses[std::size_t(h.bodyPose)].count)
                    d.bodyPose = h.bodyPose;
            }
            d.lod = d.bodyPose < 0 && smallOnScreen(f, g, at);
            if (p.dissolve > 0.35f) d.alpha = 0.999f;
            draws_.push_back(d);
            continue;
        }
        Draw d;
        d.model = mi;
        d.turret = g.turret.count > 0;
        d.parts = 1;
        d.bodyM = translate(0, p.lift, 0) * h.body * rollM(p.roll) * pitchM(p.pitch);
        d.turretM = d.bodyM;
        d.shadowM = translate(at.x, at.y + 0.6f, at.z);
        d.plane[3] = at.y;
        std::memcpy(d.house, h.house, sizeof d.house);
        d.wreck[0] = p.charK;
        d.wreck[1] = p.dissolve > 0 ? -p.dissolve : p.ember;
        d.lod = smallOnScreen(f, g, at);
        // (A hulk that is crumbling away casts no shadow any more: alpha just under 1 keeps it out of the casters
        // and of the opaque group; the shader discards what is gone.)
        if (p.dissolve > 0.35f) d.alpha = 0.999f;
        if (p.dissolve < 0.999f) draws_.push_back(d);
        if (!d.turret || p.turretDissolve >= 0.999f) continue;
        // The turret, blown off: about its pivot, tumbling.
        Draw t = d;
        t.parts = 2;
        t.alpha = p.turretDissolve > 0.35f ? 0.999f : 1.0f;
        t.wreck[1] = p.turretDissolve > 0 ? -p.turretDissolve : p.ember;
        const Vec3 pv = h.pivot;
        t.turretM = translate(pv.x + p.turretOff.x, pv.y + p.turretOff.y, pv.z + p.turretOff.z) *
                    axisAngleM(p.turretAxis, p.turretAngle) * yawM(p.turretSpin) * translate(-pv.x, -pv.y, -pv.z) * h.turretM;
        t.bodyM = t.turretM;  // (culling / sorting read the body matrix's place)
        draws_.push_back(t);
    }
}

int ModelRenderer::draw(SDL_GPURenderPass* pass, SDL_GPUCommandBuffer* cmd, const ModelFrame& f) {
    {  // dynamic point lights (fragment uniform buffer 1 of model_fs)
        static PointLightsU none{};
        SDL_PushGPUFragmentUniformData(cmd, 1, f.lights ? f.lights : &none, sizeof(PointLightsU));
    }
    // (a pipeline that failed to create: nothing drawn - binding nullptr and drawing crashes SDL)
    if (draws_.empty() || pages_.empty() || pipelineFailed_ || !meshPipe_ || !shadowPipe_ || !projShadowPipe_ || !palette_) return 0;
    int calls = 0;
    ModelVU vu;
    std::memcpy(vu.viewProj, f.viewProj.m, sizeof vu.viewProj);
    ModelFU fu{};
    fu.sunDir[0] = f.sun.x;
    fu.sunDir[1] = f.sun.y;
    fu.sunDir[2] = f.sun.z;
    fu.light[0] = f.ambient;
    fu.light[1] = f.diffuse;
    fu.light[2] = 1.0f / (f.ambient + f.diffuse * f.sun.y);
    fu.light[3] = f.shroudOn ? 1.0f : 0.0f;  // (per draw below: 2 for flyers, Draw::air)
    fu.fogColor[0] = f.fogColor[0];
    fu.fogColor[1] = f.fogColor[1];
    fu.fogColor[2] = f.fogColor[2];
    fu.fogColor[3] = f.fogStart;
    fu.fog[0] = f.eye.x;
    fu.fog[1] = f.eye.y;
    fu.fog[2] = f.eye.z;
    fu.fog[3] = f.fogEnd;
    fu.map[0] = f.mapW;
    fu.map[1] = f.mapH;
    fu.map[2] = 0.45f;  // shadow darkness
    std::memcpy(fu.lightVP, f.lightViewProj.m, sizeof fu.lightVP);
    std::memcpy(fu.shadow, f.shadow, sizeof fu.shadow);
    // With the sun shadow map the models cast real shadows (drawShadowDepth): no PS1 shadow
    // polygons / projected glTF shadows on top.
    const bool shadowMap = f.shadow[0] > 0.5f && f.shadowMap;
    // The page (vertex + index buffers) of the last bound model; bind() switches it when a model is in another.
    SDL_GPUBufferBinding vb{pages_.front().vb, 0}, ib{pages_.front().ib, 0};
    // Reimagined models with PBR maps go through model_pbr_fs (it needs the shadow map bound, which the 3D
    // renderer always does; without one they fall back to model_fs).
    auto pbr = [&](const GpuModel& g) { return g.pbrTex && g.nrmTex && f.shadowMap && pbrPipe_ && pbrOpaquePipe_; };
    const GpuModel* lastBoundModel = nullptr;
    auto bind = [&](const GpuModel& g) {
        if (&g == lastBoundModel) return;
        lastBoundModel = &g;
        if (g.vb && g.vb != vb.buffer) {
            vb.buffer = g.vb;
            ib.buffer = g.ib;
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        }
        // The screen-space ambient occlusion (render3d/ssao.*) in the slot after each shader's own textures
        // (model_fs 3, model_pbr_fs 5); a white stand-in, unread, without it.
        const SDL_GPUTextureSamplerBinding ao{f.ssao && f.ssaoSampler ? f.ssao : white_, f.ssao && f.ssaoSampler ? f.ssaoSampler : linear_};
        if (pbr(g)) {
            SDL_GPUTextureSamplerBinding sb[6] = {{g.tex ? g.tex : white_, g.point ? nearest_ : linear_},
                                                  {f.shroud ? f.shroud : white_, f.linearClamp ? f.linearClamp : linear_},
                                                  {f.shadowMap, f.shadowSampler},
                                                  {g.pbrTex, linear_},
                                                  {g.nrmTex, linear_},
                                                  ao};
            SDL_BindGPUFragmentSamplers(pass, 0, sb, 6);
        } else {
            SDL_GPUTextureSamplerBinding sb[4] = {{g.tex ? g.tex : white_, g.point ? nearest_ : linear_},
                                                  {f.shroud ? f.shroud : white_, f.linearClamp ? f.linearClamp : linear_},
                                                  {f.shadowMap, f.shadowSampler},
                                                  ao};
            SDL_BindGPUFragmentSamplers(pass, 0, sb, f.shadowMap ? 4 : 2);
        }
    };
    // The parts drawn for a draw: the simplified version when it is small on screen.
    auto bodyOf = [&](const GpuModel& g, const Draw& d) -> const Range& {
        return d.lod ? g.lodBody : d.bodyPose >= 0 ? g.bodyPoses[std::size_t(d.bodyPose)] : g.body;
    };
    auto drawRange = [&](const Range& r, const Mat4& m, int palette, const float* unfold = nullptr, const float* drive = nullptr) {
        if (!r.count) return;
        std::memcpy(vu.model, m.m, sizeof vu.model);
        for (int k = 0; k < 3; ++k) vu.drive[k] = drive ? drive[k] : 0.0f;
        vu.skin[0] = float(palette);
        vu.skin[1] = unfold ? unfold[0] : 0.0f;  // drop-in unfold (model_vs)
        vu.skin[2] = unfold ? unfold[1] : 0.0f;
        vu.skin[3] = unfold ? unfold[2] : 0.0f;  // Assemble progress 1 + p (model_vs)
        SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
        SDL_DrawGPUIndexedPrimitives(pass, r.count, 1, r.first, 0, 0);
        ++calls;
    };
    // Vertex storage buffer 0 of every model vertex shader: the joint palette; fragment storage buffer 0 of
    // model_fs: the light grid (render3d/lights.hpp).
    auto bindPalette = [&] {
        SDL_BindGPUVertexStorageBuffers(pass, 0, &palette_, 1);
        bindLightGrid(pass, f.lightGrid, lightFallback_, dev_);
    };
    // Shadows first (darken the terrain, no depth write), then the meshes.
    SDL_BindGPUGraphicsPipeline(pass, shadowPipe_);
    SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
    SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    bindPalette();
    SDL_PushGPUFragmentUniformData(cmd, 0, &fu, sizeof fu);
    for (const Draw& d : draws_) {
        const GpuModel& g = gpu_[std::size_t(d.model)];
        if (!g.shadow.count || d.alpha < 1 || shadowMap) continue;
        bind(g);
        drawRange(g.shadow, d.shadowM, -1);
    }
    // glTF models: the body + turret flattened onto the ground plane along the sun.
    bool projBound = false;
    for (const Draw& d : draws_) {
        const GpuModel& g = gpu_[std::size_t(d.model)];
        if (!g.projectShadow || d.alpha < 1 || shadowMap) continue;
        if (!projBound) {
            SDL_BindGPUGraphicsPipeline(pass, projShadowPipe_);
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            bindPalette();
            SDL_PushGPUFragmentUniformData(cmd, 0, &fu, sizeof fu);
            projBound = true;
        }
        bind(g);
        ShadowVU su;
        std::memcpy(su.viewProj, f.viewProj.m, sizeof su.viewProj);
        su.sun[0] = f.sun.x;
        su.sun[1] = f.sun.y;
        su.sun[2] = f.sun.z;
        su.sun[3] = 0;
        std::memcpy(su.plane, d.plane, sizeof su.plane);
        auto one = [&](const Range& r, const Mat4& m, int palette, bool gear = false) {
            if (!r.count) return;
            for (int k = 0; k < 3; ++k) su.drive[k] = gear ? d.drive[k] : 0.0f;
            std::memcpy(su.model, m.m, sizeof su.model);
            su.skin[0] = float(palette);
            su.skin[1] = d.unfold[0];
            su.skin[2] = d.unfold[1];
            su.skin[3] = d.unfold[2];
            SDL_PushGPUVertexUniformData(cmd, 0, &su, sizeof su);
            SDL_DrawGPUIndexedPrimitives(pass, r.count, 1, r.first, 0, 0);
            ++calls;
        };
        const Mat4 sq = squashAbove(d.plane[3], d.buildK);
        if (d.parts & 1) one(bodyOf(g, d), sq * d.bodyM, d.palette, true);
        if (d.turret && (d.parts & 2)) one(d.lod ? g.lodTurret : g.turret, sq * d.turretM, -1);
    }
    SDL_BindGPUGraphicsPipeline(pass, meshPipe_);
    SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
    SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    bindPalette();
    const bool gradeOn = f.lights && f.lights->grade[0] > 0;  // docs/3d-mode.md "Realistic grade"
    auto drawMesh = [&](const Draw& d, float walkMode) {
        const GpuModel& g = gpu_[std::size_t(d.model)];
        fu.house[0] = d.house[0];
        fu.house[1] = d.house[1];
        fu.house[2] = d.house[2];
        if (gradeOn) {  // Realistic grade: the house colour stays an accent (the picture's grade takes a quarter away)
            const float hl = 0.299f * d.house[0] + 0.587f * d.house[1] + 0.114f * d.house[2];
            for (int k = 0; k < 3; ++k) fu.house[k] = std::clamp(hl + (d.house[k] - hl) * 1.35f, 0.0f, 1.0f);
        }
        fu.house[3] = d.flash;
        fu.sunDir[3] = d.alpha;
        fu.map[3] = d.emit;
        std::memcpy(fu.walk, d.walk, sizeof fu.walk);
        fu.walkMode[0] = walkMode;
        std::memcpy(fu.walkMode + 1, d.build, sizeof d.build);
        std::memcpy(fu.gplane, d.plane, sizeof fu.gplane);
        fu.light[3] = !f.shroudOn ? 0.0f : d.air ? 2.0f : 1.0f;
        fu.dust[0] = d.dustBand > 0 ? 1.0f / d.dustBand : 0.0f;
        fu.dust[1] = d.wreck[0] > 0 ? 0.25f : 1.0f;  // (a hulk: soot, hardly any sand yet)
        fu.dust[2] = d.wreck[0];  // vehicle wrecks: a hulk's char / embers (0, 0 = a live model)
        fu.dust[3] = d.wreck[1];
        SDL_PushGPUFragmentUniformData(cmd, 0, &fu, sizeof fu);
        bind(g);
        const bool houseOnTurret = g.houseOnTurret && d.turret;
        if (d.parts & 1) drawRange(bodyOf(g, d), d.bodyM, d.palette, d.unfold, d.drive);
        if (d.ghost) return;  // (flyer motion's faint wing: the wing triangles only)
        if (d.parts & (houseOnTurret ? 2 : 1))
            drawRange(d.lod ? g.lodHouse : g.house, houseOnTurret ? d.turretM : d.bodyM, houseOnTurret ? -1 : d.palette, d.unfold,
                      houseOnTurret ? nullptr : d.drive);
        if (d.turret && (d.parts & 2)) drawRange(d.lod ? g.lodTurret : g.turret, d.turretM, -1, d.unfold);
    };
    // Walkable cells (docs/3d-models.md "Walkable cells"; the original draws units over the building
    // sprite): a building with units on its walkable cells (walkRef > 0, walk[2] = its cell mask)
    // leaves out its parts above those cells here; every mesh writes its stencil reference (such
    // units: their building's, the rest 0), so the stencil ends up naming the front-most unit.
    bool walking = false;
    int ref = -1;
    auto stencilRef = [&](int r) {
        if (walkPipe_ && r != ref) SDL_SetGPUStencilReference(pass, Uint8(r));
        ref = r;
    };
    // Opaque first (without blending), then the blended ones: build-up holograms, translucent (stealth) last.
    auto blended = [](const Draw& d) { return d.alpha < 1 || d.build[1] > 0; };
    // Group opaque draws by (pbr, model) to minimize pipeline switches and redundant sampler/VB binds,
    // while preserving original submission order for blended groups (1 and 2).
    auto drawGroup = [&](const Draw& d) { return d.alpha < 1 ? 2 : blended(d) || !meshOpaquePipe_ ? 1 : 0; };
    std::stable_sort(draws_.begin(), draws_.end(), [&](const Draw& a, const Draw& b) {
        const int ga = drawGroup(a), gb = drawGroup(b);
        if (ga != gb) return ga < gb;
        if (ga != 0) return false;
        const bool pa = pbr(gpu_[std::size_t(a.model)]), pb = pbr(gpu_[std::size_t(b.model)]);
        if (pa != pb) return pa < pb;
        return a.model < b.model;
    });
    if (meshOpaquePipe_) {
        SDL_BindGPUGraphicsPipeline(pass, meshOpaquePipe_);
        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        bindPalette();
    }
    // model_pbr_fs tuning: fragment uniform buffer 2 (only pushed when such a model is drawn).
    bool anyPbr = false;
    for (const Draw& d : draws_) anyPbr |= pbr(gpu_[std::size_t(d.model)]);
    if (anyPbr) SDL_PushGPUFragmentUniformData(cmd, 2, pbrK_, sizeof pbrK_);
    SDL_GPUGraphicsPipeline* bound = meshOpaquePipe_ ? meshOpaquePipe_ : nullptr;
    auto use = [&](SDL_GPUGraphicsPipeline* p) {
        if (!p || p == bound) return;
        SDL_BindGPUGraphicsPipeline(pass, p);
        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        bindPalette();
        bound = p;
        lastBoundModel = nullptr;
    };
    bool blendBound = !meshOpaquePipe_;
    for (const Draw& d : draws_) {
        if (d.shadowOnly) continue;
        const int group = drawGroup(d);
        if (group > 0 && !blendBound) {
            SDL_BindGPUGraphicsPipeline(pass, meshPipe_);
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            bindPalette();
            blendBound = true;
            bound = meshPipe_;
            lastBoundModel = nullptr;
        }
        if (anyPbr) {  // (Reimagined) switch between the plain and the PBR pipeline of the group
            const bool p = pbr(gpu_[std::size_t(d.model)]);
            use(group == 0 ? (p ? pbrOpaquePipe_ : meshOpaquePipe_) : (p ? pbrPipe_ : meshPipe_));
        }
        const bool walkBuilding = d.walkRef > 0 && d.walk[2] > 0;
        walking |= walkBuilding;
        stencilRef(d.walkRef > 0 && !walkBuilding ? d.walkRef : 0);
        drawMesh(d, walkBuilding ? 1.0f : 0.0f);
    }
    // Then those parts, depth-tested as usual, except over the pixels where one of the building's
    // own units is the front-most surface: the unit stays drawn over them, from any camera angle,
    // while the building's solid cells, other buildings and the terrain still hide it.
    static const bool walkDebug = std::getenv("D2K_WALK_DEBUG") != nullptr;  // leave the walkable parts out
    if (walking && walkPipe_ && !walkDebug) {
        SDL_BindGPUGraphicsPipeline(pass, walkPipe_);
        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        bindPalette();
        bound = walkPipe_;
        lastBoundModel = nullptr;
        for (const Draw& d : draws_) {
            if (d.walkRef <= 0 || d.walk[2] <= 0 || d.shadowOnly) continue;
            if (anyPbr) use(pbr(gpu_[std::size_t(d.model)]) && pbrWalkPipe_ ? pbrWalkPipe_ : walkPipe_);
            stencilRef(d.walkRef);
            drawMesh(d, 2.0f);
        }
        stencilRef(0);
    }
    return calls;
}

// The meshes as casters of the sun shadow map (docs/3d-mode.md "Sun shadows"): depth only,
// opaque models only (stealthed ones cast nothing).
int ModelRenderer::drawShadowDepth(SDL_GPURenderPass* pass, SDL_GPUCommandBuffer* cmd, const ModelFrame& f) {
    if (draws_.empty() || pages_.empty() || !meshPipe_ || !dev_ || !palette_) return 0;
    if (!depthPipe_ || depthPipeFmt_ != f.shadowFormat) {
        for (SDL_GPUGraphicsPipeline** p : {&depthPipe_, &viewDepthPipe_}) {
            if (*p) SDL_ReleaseGPUGraphicsPipeline(dev_, *p);
            *p = nullptr;
        }
        depthPipeFmt_ = f.shadowFormat;
        SDL_GPUShader* vs = createShader(dev_, ShaderId::ModelVs, 0, 1, 1);
        SDL_GPUShader* fs = createShader(dev_, ShaderId::DepthFs, 0, 0);
        if (vs && fs) {
            SDL_GPUGraphicsPipelineCreateInfo pi{};
            pi.vertex_shader = vs;
            pi.fragment_shader = fs;
            const VertexLayout layout;
            pi.vertex_input_state = layout.state();
            pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
            pi.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
            pi.rasterizer_state.enable_depth_clip = gpuDepthClip();
            pi.rasterizer_state.enable_depth_bias = true;
            pi.rasterizer_state.depth_bias_constant_factor = 2.0f;
            pi.rasterizer_state.depth_bias_slope_factor = 2.5f;
            pi.depth_stencil_state.enable_depth_test = true;
            pi.depth_stencil_state.enable_depth_write = true;
            pi.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
            pi.target_info.num_color_targets = 0;
            pi.target_info.depth_stencil_format = f.shadowFormat;
            pi.target_info.has_depth_stencil_target = true;
            depthPipe_ = createPipeline(dev_, pi, "models depthPipe");
            if (!depthPipe_) SDL_Log("3D models: shadow pipeline failed: %s", SDL_GetError());
            // The same without the bias, for a depth seen from the camera (ModelFrame::depthBias false).
            pi.rasterizer_state.enable_depth_bias = false;
            pi.rasterizer_state.depth_bias_constant_factor = 0;
            pi.rasterizer_state.depth_bias_slope_factor = 0;
            viewDepthPipe_ = createPipeline(dev_, pi, "models viewDepthPipe");
        }
        for (SDL_GPUShader* s2 : {vs, fs})
            if (s2) SDL_ReleaseGPUShader(dev_, s2);
    }
    SDL_GPUGraphicsPipeline* pipe = f.depthBias || !viewDepthPipe_ ? depthPipe_ : viewDepthPipe_;
    if (!pipe) return 0;
    SDL_BindGPUGraphicsPipeline(pass, pipe);
    SDL_GPUBufferBinding vb{pages_.front().vb, 0}, ib{pages_.front().ib, 0};
    SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
    SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    SDL_BindGPUVertexStorageBuffers(pass, 0, &palette_, 1);
    auto usePage = [&](const GpuModel& g) {
        if (!g.vb || g.vb == vb.buffer) return;
        vb.buffer = g.vb;
        ib.buffer = g.ib;
        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    };
    ModelVU vu;
    std::memcpy(vu.viewProj, f.lightViewProj.m, sizeof vu.viewProj);
    int calls = 0;
    auto drawRange = [&](const Range& r, const Mat4& m, int palette, const float* unfold = nullptr, const float* drive = nullptr) {
        if (!r.count) return;
        std::memcpy(vu.model, m.m, sizeof vu.model);
        for (int k = 0; k < 3; ++k) vu.drive[k] = drive ? drive[k] : 0.0f;
        vu.skin[0] = float(palette);
        vu.skin[1] = unfold ? unfold[0] : 0.0f;  // drop-in unfold (model_vs)
        vu.skin[2] = unfold ? unfold[1] : 0.0f;
        vu.skin[3] = unfold ? unfold[2] : 0.0f;  // Assemble progress 1 + p (model_vs)
        SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof vu);
        SDL_DrawGPUIndexedPrimitives(pass, r.count, 1, r.first, 0, 0);
        ++calls;
    };
    const bool cull = f.depthCull[0] <= f.depthCull[2];
    for (const Draw& d : draws_) {
        if (d.alpha < 1 || (d.shadowOnly && !f.depthBias)) continue;  // (the camera's depth: no hidden flyers)
        if (cull && (d.bodyM.m[12] < f.depthCull[0] || d.bodyM.m[12] > f.depthCull[2] || d.bodyM.m[14] < f.depthCull[1] ||
                     d.bodyM.m[14] > f.depthCull[3]))
            continue;
        const GpuModel& g = gpu_[std::size_t(d.model)];
        usePage(g);
        const Mat4 sq = squashAbove(d.plane[3], d.buildK), body = sq * d.bodyM, turret = sq * d.turretM;
        const bool houseOnTurret = g.houseOnTurret && d.turret;
        if (d.parts & 1)
            drawRange(d.lod ? g.lodBody : d.bodyPose >= 0 ? g.bodyPoses[std::size_t(d.bodyPose)] : g.body, body, d.palette, d.unfold,
                      d.drive);
        if (d.parts & (houseOnTurret ? 2 : 1))
            drawRange(d.lod ? g.lodHouse : g.house, houseOnTurret ? turret : body, houseOnTurret ? -1 : d.palette, d.unfold,
                      houseOnTurret ? nullptr : d.drive);
        if (d.turret && (d.parts & 2)) drawRange(d.lod ? g.lodTurret : g.turret, turret, -1, d.unfold);
    }
    return calls;
}

}  // namespace d2k::render3d
