// Networked multiplayer, platform side (platform/net_game.hpp, docs/multiplayer.md Phase B).

#include "platform/net_game.hpp"
#include "platform/safe_fs.hpp"

#include "formats/content_manifest.hpp"
#include "formats/io.hpp"
#include "formats/mission_ini.hpp"
#include "game/coop.hpp"
#include "platform/data_dir.hpp"
#include "game/save_check.hpp"
#include "game/savegame.hpp"
#include "platform/mp_start.hpp"
#include "platform/mp_downloads.hpp"
#include "platform/mp_files.hpp"
#include "platform/saves.hpp"
#include "render/ui_text.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <thread>

namespace d2k::platform {

namespace {

std::uint64_t steadyMs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

std::uint64_t mpRulesHash(const std::string& dataDir) { return formats::rulesFingerprint(dataDir); }

formats::ContentManifest mpContent(const std::string& dataDir, bool mission, const std::string& file, const std::string& campaignId,
                                   const std::string& overlay) {
    return mission ? formats::missionContent(dataDir, builtinMissionDirs(), file, campaignId, overlay)
                   : formats::skirmishContent(dataDir, file, overlay);
}

std::uint64_t mpDataHash(const std::string& dataDir, const std::string& map) { return formats::skirmishContent(dataDir, map).fingerprint(); }

std::uint64_t mpDataHash(const std::string& dataDir, const game::MpStart& m) {
    const bool mission = m.campaign();
    const std::string& file = mission ? m.mission : m.map;
    const std::uint64_t mine = mpContent(dataDir, mission, file, m.campaignId).fingerprint();
    if (mine == m.dataHash || m.dataHash == 0) return mine;
    // The files received in the lobby (platform/mp_downloads.hpp) for the host's fingerprint.
    if (const std::string ov = mpDownloadDir(m.dataHash); !ov.empty()) return mpContent(dataDir, mission, file, m.campaignId, ov).fingerprint();
    return mine;
}

bool mpCanStartWithLocalContent(const std::string& dataDir, const game::MpStart& m) {
    if (m.saveHash) return mpDataHash(dataDir, m) == m.dataHash;
    const auto& file = m.campaign() ? m.mission : m.map;
    return mpContent(dataDir, m.campaign(), file, m.campaignId, mpDownloadDir(m.dataHash)).complete;
}

std::uint64_t mpContentHash(const std::string& dataDir, const net::LobbySettings& set) {
    if (set.loading()) return 0;  // a saved game has its own check (the save's content hash)
    const bool mission = set.mode == net::LobbyMode::CoopCampaign;
    const std::string& file = mission ? set.mission : set.map;
    if (file.empty()) return 0;
    const std::uint64_t mine = mpContent(dataDir, mission, file, set.campaignId).lobbyHash();
    if (mine == set.contentHash || set.contentHash == 0) return mine;
    // A joiner that received these files before (or just now): the download folder of the host's fingerprint.
    if (const std::string ov = mpDownloadDir(set.contentHash); !ov.empty()) {
        const std::uint64_t got = mpContent(dataDir, mission, file, set.campaignId, ov).lobbyHash();
        if (got == set.contentHash) return got;
    }
    return mine;
}

std::uint32_t parseMpRules(const std::string& list) {
    namespace r = game::mp_rules;
    std::uint32_t v = 0;
    std::size_t p = 0;
    while (p <= list.size()) {
        const std::size_t q = std::min(list.find(',', p), list.size());
        const std::string k = list.substr(p, q - p);
        if (k == "dynamic-fog") v |= r::kDynamicFog;
        else if (k == "modern") v |= r::kModernMovement;
        else if (k == "unlimited-units") v |= r::kUnlimitedUnits;
        else if (k == "rally") v |= r::kRallyPoints;
        else if (k == "queue") v |= r::kExtendedQueue;
        else if (k == "attack-move") v |= r::kAttackMove;
        else if (k == "patrol") v |= r::kPatrol;
        else if (k == "veterancy") v |= r::kVeterancy;
        else if (k == "build-plans") v |= r::kBuildPlans;
        else if (k == "unlimited-orders") v |= r::kUnlimitedOrders;
        else if (k == "pause" || k == "tactical-pause") v |= r::kTacticalPause;
        else if (!k.empty() && k != "none") SDL_Log("--mp-rules: unknown rule '%s'", k.c_str());
        p = q + 1;
    }
    return v;
}


GameStart gameStartOf(const game::MpStart& m) {
    GameStart g;
    g.map = m.campaign() ? m.mission : m.map;
    g.tileset = m.tileset;
    g.skirmish = !m.campaign();
    g.title = render::trf(m.campaign() ? "Co-op - %s" : "Multiplayer - %s", g.map.c_str());
    g.sk.playerHouse = m.players.empty() ? 0 : m.players[0].house;
    g.sk.aiPlayers = std::max(0, static_cast<int>(m.players.size()) - m.humanCount());
    g.sk.techLevel = m.techLevel;
    g.sk.startingCredits = m.startingCredits;
    g.sk.unitCount = m.unitCount;
    g.sk.worms = m.worms;
    g.sk.difficulty = m.difficulty;
    g.sk.crates = m.crates;
    g.movement = (m.rules & game::mp_rules::kModernMovement) ? 1 : 0;
    g.mp = m;
    g.contentOverlay = mpDownloadDir(m.dataHash);  // community files received in the lobby (verified for this fingerprint)
    return g;
}

std::unique_ptr<game::World> makeMpWorld(const GameData& g, const game::MpStart& m) {
    game::Rules rules = rulesOf(g);
    if (!m.campaign()) {
        const formats::TechPos* techPos = g.haveTechPos ? &g.techPos : nullptr;
        return std::make_unique<game::World>(g.map, g.mission, g.tileAtr, g.tileData, rules, game::skirmishSetupOf(m, techPos));
    }
    rules.unlimitedObjects = (m.rules & game::mp_rules::kUnlimitedUnits) != 0;
    auto w = std::make_unique<game::World>(g.map, g.mission, g.tileAtr, g.tileData, rules, m.missionSide, -1, std::clamp(m.difficulty, 0, 2));
    game::applyMpCampaign(*w, m, g.haveTechPos ? &g.techPos : nullptr);
    return w;
}

CoopMissionInfo coopMissionInfo(const std::string& dataDir, const std::string& map) {
    CoopMissionInfo out;
    try {
        GameStart st;
        st.map = map;
        const GameData g = loadGameData(dataDir, st);
        const int own = g.playerSide & 7;
        const game::World w(g.map, g.mission, g.tileAtr, g.tileData, rulesOf(g), own, -1, 1);
        out.plan = game::analyseCoopMission(w, g.mission, std::filesystem::path(map).stem().string());
        out.missionSide = own;
        out.missionHouse = out.plan.missionHouse;
        out.allySide = out.plan.allySide;
        out.allyHouse = out.plan.allyHouse;
        out.ok = true;
    } catch (const std::exception& e) {
        out.error = e.what();
    }
    return out;
}

void coopInto(net::LobbySettings& set, const CoopMissionInfo& ci) {
    const game::CoopPlan& p = ci.plan;
    set.missionSide = ci.ok ? ci.missionSide : -1;
    set.missionHouse = ci.missionHouse;
    set.allySide = ci.ok ? ci.allySide : -1;
    set.allyHouse = ci.allyHouse;
    set.coopAvail = 0;
    for (int m = 0; m < game::kCoopModes; ++m) {
        if (ci.ok && p.available[static_cast<std::size_t>(m)]) set.coopAvail |= static_cast<std::uint8_t>(1u << m);
        set.coopReason[static_cast<std::size_t>(m)] = static_cast<std::uint8_t>(p.reason[static_cast<std::size_t>(m)]);
    }
    set.coopAvail |= 1;  // shared: always
    set.coopReasonArg = p.reasonArg;
    set.partnerSide = p.available[2] ? p.freeSide : -1;
    set.spawnX = p.spawnX;
    set.spawnY = p.spawnY;
    set.usedColours = p.usedColours;
    set.coopMode = ci.ok ? game::bestCoopMode(p) : game::CoopMode::Shared;
}

namespace {

// The campaign missions of the co-op table, in a fixed order: A, H, O 1..9 with the variants this data
// has (maps/ or Missions/), then the built-in campaigns' missions (sorted).
std::vector<std::string> coopTableMissions(const std::string& dataDir) {
    std::vector<std::string> out;
    const std::string mapsDir = formats::dataSubdir(dataDir, "maps"), missionsDir = formats::missionsDir(dataDir);
    for (char h : {'A', 'H', 'O'})
        for (int n = 1; n <= 9; ++n)
            for (int v = 1; v <= 3; ++v) {
                const std::string file = std::string(1, h) + std::to_string(n) + "V" + std::to_string(v) + ".MAP";
                if (!formats::findFileNoCase(mapsDir, file).empty() || (!missionsDir.empty() && !formats::findFileNoCase(missionsDir, file).empty()))
                    out.push_back(file);
            }
    for (const std::string& dir : builtinMissionDirs()) {
        std::vector<std::string> stems;
        formats::forEachDirEntry(dir, [&](const std::filesystem::directory_entry& e) {
            std::string ext = e.path().extension().string(), name = e.path().filename().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".ini" && name != "campaign.ini" && !formats::isLocalizedIniName(name)) stems.push_back(e.path().stem().string());
        });
        std::sort(stems.begin(), stems.end());
        for (const std::string& stem : stems) {
            const formats::MissionFiles f = formats::findBuiltinMission(dataDir, {dir}, stem);
            if (!f.mis.empty() && !f.map.empty()) out.push_back(stem + ".MAP");
        }
    }
    return out;
}

// One overview image: terrain (sand, rock = buildable, impassable dark), spice, the objects of the player
// (blue), allies (green), enemies (red), the window around the spawn (yellow outline) and the MCV cell.
// The chosen plateau: its free buildable area lightened, the rock plateau's outline cyan.
void coopReviewImage(const GameData& g, const game::World& w, const game::CoopPlan& p, const std::vector<std::uint8_t>& areaMask,
                     const std::string& path) {
    const int W = w.width(), H = w.height(), k = 4;
    SDL_Surface* s = SDL_CreateSurface(W * k, H * k, SDL_PIXELFORMAT_RGB24);
    if (!s) return;
    auto put = [&](int x, int y, std::uint8_t r, std::uint8_t gr, std::uint8_t b) {
        if (x < 0 || y < 0 || x >= W || y >= H) return;
        const SDL_Rect rc{x * k, y * k, k, k};
        SDL_FillSurfaceRect(s, &rc, SDL_MapSurfaceRGB(s, r, gr, b));
    };
    using namespace game::cell_flags;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const std::uint32_t f = w.cell(x, y).flags;
            if (f & kSpiceMask) put(x, y, 200, 110, 40);
            else if (f & kBuildOn) put(x, y, 130, 120, 105);
            else if (f & kDriveOn) put(x, y, 215, 185, 120);
            else put(x, y, 60, 50, 40);
            if (areaMask.size() == static_cast<std::size_t>(W) * H && areaMask[static_cast<std::size_t>(y) * W + x] == 2 && !(f & kSpiceMask))
                put(x, y, 175, 168, 150);
        }
    const int me = p.missionSide;
    for (int sd = 0; sd < game::kMaxSides; ++sd) {
        const game::Side& S = w.sides()[static_cast<std::size_t>(sd)];
        const int dip = g.mission.allegiance[static_cast<std::size_t>(me)][static_cast<std::size_t>(sd)];
        std::uint8_t r = 220, gr = 30, b = 30;
        if (sd == me) r = 40, gr = 80, b = 230;
        else if (dip == 0) r = 40, gr = 190, b = 60;
        else if (dip == 2) r = 200, gr = 200, b = 200;
        for (int i = S.firstBuilding; i != -1; i = S.nextObject(i)) {
            const game::Building& bl = S.buildings[static_cast<std::size_t>(i)];
            const std::uint32_t mask = w.buildingTemplate(bl).tilesOccupiedAll;
            for (int q = 0; q < 16; ++q)
                if (mask & (1u << q)) put(bl.tileX + (q & 3), bl.tileY + (q >> 2), r, gr, b);
        }
        for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
            const game::Unit& u = S.units[static_cast<std::size_t>(i)];
            const SDL_Rect rc{u.blockFromX * k + 1, u.blockFromY * k + 1, k - 2, k - 2};
            SDL_FillSurfaceRect(s, &rc, SDL_MapSurfaceRGB(s, r, gr, b));
        }
    }
    if (areaMask.size() == static_cast<std::size_t>(W) * H) {  // the plateau's outline: edges between in and out
        const Uint32 cyan = SDL_MapSurfaceRGB(s, 0, 230, 255);
        auto in = [&](int x, int y) { return x >= 0 && y >= 0 && x < W && y < H && areaMask[static_cast<std::size_t>(y) * W + x] != 0; };
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                if (!in(x, y)) continue;
                if (!in(x - 1, y)) { const SDL_Rect r{x * k, y * k, 1, k}; SDL_FillSurfaceRect(s, &r, cyan); }
                if (!in(x + 1, y)) { const SDL_Rect r{x * k + k - 1, y * k, 1, k}; SDL_FillSurfaceRect(s, &r, cyan); }
                if (!in(x, y - 1)) { const SDL_Rect r{x * k, y * k, k, 1}; SDL_FillSurfaceRect(s, &r, cyan); }
                if (!in(x, y + 1)) { const SDL_Rect r{x * k, y * k + k - 1, k, 1}; SDL_FillSurfaceRect(s, &r, cyan); }
            }
    }
    if (p.spawnX >= 0) {
        const int half = game::coop_rules::kWindow / 2;
        const Uint32 yel = SDL_MapSurfaceRGB(s, 255, 230, 0);
        const int x0 = (p.spawnX - half) * k, y0 = (p.spawnY - half) * k, sz = game::coop_rules::kWindow * k;
        const SDL_Rect edges[4] = {{x0, y0, sz, 2}, {x0, y0 + sz - 2, sz, 2}, {x0, y0, 2, sz}, {x0 + sz - 2, y0, 2, sz}};
        for (const SDL_Rect& e : edges) SDL_FillSurfaceRect(s, &e, yel);
        const SDL_Rect c{(p.spawnX - 1) * k, (p.spawnY - 1) * k, 3 * k, 3 * k};
        SDL_FillSurfaceRect(s, &c, SDL_MapSurfaceRGB(s, 255, 0, 255));
    }
    SDL_SavePNG(s, path.c_str());
    SDL_DestroySurface(s);
}

}  // namespace

std::string coopTable(const std::string& dataDir, const std::string& reviewDir) {
    std::string out =
        "; Co-op modes per campaign mission (docs/multiplayer.md \"Co-op modes\"). GENERATED by\n"
        ";   d2k --coop-table assets/coop/missions.ini\n"
        "; from the game data (game::analyseCoopMission + the override table in src/game/coop.cpp); game_test\n"
        "; checks that the analysis still gives this file. Modes: Shared / Ally / OwnBase; Spawn = the MCV cell.\n";
    for (const std::string& map : coopTableMissions(dataDir)) {
        const std::string stem = std::filesystem::path(map).stem().string();
        try {
            GameStart st;
            st.map = map;
            const GameData g = loadGameData(dataDir, st);
            const game::World w(g.map, g.mission, g.tileAtr, g.tileData, rulesOf(g), g.playerSide & 7, -1, 1);
            std::vector<std::uint8_t> areaMask;
            const game::CoopPlan p = game::analyseCoopMission(w, g.mission, stem, reviewDir.empty() ? nullptr : &areaMask);
            out += "\n" + game::coopPlanIni(stem, p);
            if (!reviewDir.empty()) coopReviewImage(g, w, p, areaMask, reviewDir + "/" + stem + ".png");
        } catch (const std::exception& e) {
            out += "\n[" + stem + "]\nError=" + e.what() + "\n";
        }
    }
    return out;
}

net::LobbySettings lobbySettingsFrom(const Options& o, const Settings& s, const std::string& dataDir) {
    net::LobbySettings t;
    t.map = o.map.empty() ? Options::kDefaultMap : o.map;
    t.mapTitle = t.map;
    t.maxPlayers = 8;
    t.techLevel = s.skirmishTech;
    t.credits = static_cast<std::uint32_t>(s.skirmishCredits);
    t.unitCount = s.skirmishUnits;
    t.worms = s.skirmishWorms;
    t.difficulty = s.skirmishDifficulty;
    t.crates = s.skirmishCrates;
    t.rules = o.mpRulesSet ? parseMpRules(o.mpRules) : lobbyRulesOf(s);
    if (o.gameSpeed >= 0) t.gameSpeed = std::clamp(o.gameSpeed, Settings::kMinGameSpeed, Settings::kMaxGameSpeed);
    if (o.mpDelay >= 0) {  // a fixed input delay for the whole game
        t.inputDelay = std::max(1, o.mpDelay);
        t.adaptiveDelay = false;
    }
    if (o.mpPauses >= -1) t.pauses = o.mpPauses;
    if (o.mpPauseWho == "consent") t.pauseWho = game::PauseWho::Consent;
    if (o.mpPauseMax >= 0) t.pauseMaxSec = o.mpPauseMax;
    if (o.mpPauseOrders >= 0) t.pauseOrders = o.mpPauseOrders == 1;
    if (o.mpDayNight >= 0) t.dayNight = static_cast<std::uint8_t>(o.mpDayNight);
    if (o.mpMode == "coop") t.mode = net::LobbyMode::CoopSkirmish;
    if (o.mpMode == "campaign" || !o.mpMission.empty()) {
        t.mode = net::LobbyMode::CoopCampaign;
        t.mission = o.mpMission.empty() ? std::string("A4V1.MAP") : o.mpMission;
        t.missionTitle = t.mission;
        const CoopMissionInfo ci = coopMissionInfo(dataDir, t.mission);
        coopInto(t, ci);
        if (!ci.ok) SDL_Log("mp: %s: %s", t.mission.c_str(), ci.error.c_str());
        // --mp-coop shared|ally|own (--mp-ally = ally); without it the mission's best mode.
        const std::string want = o.mpAlly ? std::string("ally") : o.mpCoop;
        if (want == "shared") t.coopMode = game::CoopMode::Shared;
        else if (want == "ally") t.coopMode = game::CoopMode::Ally;
        else if (want == "own") t.coopMode = game::CoopMode::OwnBase;
        if (!t.coopOffers(t.coopMode)) {
            SDL_Log("mp: %s does not offer that co-op mode: shared base", t.mission.c_str());
            t.coopMode = game::CoopMode::Shared;
        }
    }
    return t;
}

void NetGame::measuredStep(game::World& world) {
    const auto before = SDL_GetTicksNS();
    session->step(world);
    double sync = 0;
    const auto tick = world.gameTicks();
    if (session->lastSyncTick() == tick) {
        sync = session->lastHashMs();
        const auto every = std::max(1u, std::uint32_t(session->start().syncEvery));
        if ((tick / every) % 4 == 0) sync += session->lastSnapshotMs();
    }
    frameSimulationMs_ += std::max(0.0, (SDL_GetTicksNS() - before) / 1e6 - sync);
    frameSyncMs_ += sync;
}

void NetGame::sampleFrame(std::uint32_t tick, std::uint64_t totalWaitNs) {
    const auto now = SDL_GetTicksNS();
    if (!firstFrame_) firstFrame_ = now;
    const double seconds = (now - firstFrame_) / 1e9;
    if (windows_.empty() || seconds >= windows_.back().seconds + 1.0) {
        windows_.emplace_back();
        auto& next = windows_.back();
        next.firstTick = tick;
        next.seconds = seconds;
    }
    auto& row = windows_.back();
    row.lastTick = tick;
    const double frame = lastFrame_ ? (now - lastFrame_) / 1e6 : 0;
    const double wait = (totalWaitNs - previousWait_) / 1e6;
    if (frame >= row.maxFrameMs) {
        row.maxFrameMs = frame;
        row.worstTick = tick;
        row.worstSimulationMs = frameSimulationMs_;
        row.worstSyncMs = frameSyncMs_;
        row.worstWaitMs = wait;
        row.path = online ? online->pathSummary() : "lan";
    }
    row.simulationMs += frameSimulationMs_;
    row.syncMs += frameSyncMs_;
    row.waitMs += wait;
    frameSimulationMs_ = frameSyncMs_ = 0;
    previousWait_ = totalWaitNs;
    lastFrame_ = now;
}

void NetGame::writePerformance() {
    if (windows_.empty() || reportDir.empty()) return;
    const auto dir = std::filesystem::u8path(reportDir).parent_path() / "performance";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    const auto file = dir / ("match-" + std::to_string(stamp) + "-P" + std::to_string(session->localPlayer() + 1) + ".csv");
    std::ofstream out(file);
    out.imbue(std::locale::classic());
    out << "seconds,first_tick,last_tick,worst_frame_end_tick,max_frame_ms,simulation_ms,sync_ms,order_wait_ms,"
           "worst_simulation_ms,worst_sync_ms,worst_order_wait_ms,worst_frame_route\n";
    out << std::fixed << std::setprecision(3);
    for (const auto& r : windows_)
        out << r.seconds << ',' << r.firstTick << ',' << r.lastTick << ',' << r.worstTick << ',' << r.maxFrameMs << ','
            << r.simulationMs << ',' << r.syncMs << ',' << r.waitMs << ',' << r.worstSimulationMs << ',' << r.worstSyncMs
            << ',' << r.worstWaitMs << ",\"" << r.path << "\"\n";
    out.close();
    SDL_Log("Multiplayer performance report %s: %s", out ? "saved" : "write failed", file.generic_u8string().c_str());
}

NetGame::~NetGame() {
    writePerformance();
    if (!session || !transport) return;
    if (session->state() == net::NetSession::State::Running) {
        std::uint64_t now = steadyMs();
        session->leave(now);
        while (!session->leaveDone(now)) {
            session->poll(now);
            session->flush(now);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            now = steadyMs();
        }
    }
}

// --- the connection (lobby) ------------------------------------------------------------------

std::unique_ptr<NetConnect> NetConnect::host(const net::LobbySettings& set, const net::LobbyPlayer& me, std::uint16_t port,
                                             std::uint64_t rulesHash, std::string& error) {
    auto c = std::make_unique<NetConnect>();
    auto udp = std::make_unique<net::UdpTransport>();
    if (!udp->open(port ? port : net::kDefaultPort, error)) return nullptr;
    udp->acceptNewPeers(true);
    c->port_ = udp->localPort();
    c->t_ = std::move(udp);
    c->host_ = std::make_unique<net::LobbyHost>(*c->t_, set, me, rulesHash);
    c->beacon_ = std::make_unique<net::LanBeacon>();
    return c;
}

std::unique_ptr<NetConnect> NetConnect::join(const std::string& address, const std::string& name, std::uint64_t rulesHash,
                                             std::uint64_t nowMs, std::string& error) {
    std::string host;
    std::uint16_t port = 0;
    if (!net::splitHostPort(address, host, port)) {
        error = trNet("bad address \"" + address + "\" (HOST or HOST:PORT)");
        return nullptr;
    }
    auto c = std::make_unique<NetConnect>();
    auto udp = std::make_unique<net::UdpTransport>();
    if (!udp->open(0, error)) return nullptr;
    const int peer = udp->addPeer(host, port, error);
    if (peer < 0) return nullptr;
    net::UdpTransport* t = udp.get();
    c->t_ = std::move(udp);
    c->address_ = c->t_->peerName(peer);
    c->join_ = std::make_unique<net::LobbyClient>(*c->t_, peer, name, rulesHash, nowMs);
    // The mesh: a link to every other player's machine, at the address the host knows it by. A machine the host
    // sees as loopback (127.x) runs on the host's computer: that is the host's address from here.
    std::string hostIp;
    std::uint16_t hostPort = 0;
    net::splitHostPort(c->address_, hostIp, hostPort);
    c->join_->setPeerResolver([t, hostIp](const std::string& a) {
        std::string h, err;
        std::uint16_t p = 0;
        if (!net::splitHostPort(a, h, p)) return -1;
        if (h.rfind("127.", 0) == 0 && hostIp.rfind("127.", 0) != 0) h = hostIp;
        return t->addPeer(h, p, err);
    });
    return c;
}

NetConnect::~NetConnect() {
    if (!left_ && !started()) leave();
}

void NetConnect::poll(std::uint64_t nowMs) {
    if (!t_) return;
    pollNow_ = nowMs;
    if (online_) pollOnline();
    if (host_) {
        host_->poll(nowMs);
        if (beacon_ && !host_->started()) beacon_->tick(nowMs, host_->beacon(port_));
        pollTransfers(nowMs);
    }
    if (join_) {
        join_->poll(nowMs);
        // A saved game in the lobby: this machine's copy, found by its content hash (the host checks the flag).
        const std::uint64_t want = join_->lobby().set.saveHash;
        if (join_->state() == net::LobbyClient::State::InLobby && want != checkedSave_ && join_->you() >= 0) {
            checkedSave_ = want;
            savePath_ = want ? findMpSave(want) : std::string();
            join_->mine().haveSave = !savePath_.empty();
            join_->changed();
        }
        pollTransfers(nowMs);
        if (join_->state() == net::LobbyClient::State::Rejected) error_ = render::trf("The host refused: %s", trNet(join_->error()).c_str());
        if (join_->state() == net::LobbyClient::State::TimedOut) error_ = render::trf("Could not connect to %s: %s", address_.c_str(), trNet(join_->error()).c_str());
    }
}

bool NetConnect::started() const {
    return host_ ? host_->started() : join_ && join_->state() == net::LobbyClient::State::Started;
}

const game::MpStart& NetConnect::start() const { return host_ ? host_->gameStart() : join_->gameStart(); }

const net::LobbyState& NetConnect::lobby() const { return host_ ? host_->state() : join_->lobby(); }
int NetConnect::myRow() const { return host_ ? 0 : join_->you(); }
bool NetConnect::inLobby() const { return host_ || (join_ && join_->state() == net::LobbyClient::State::InLobby); }

void NetConnect::attachContent(const std::string& dataDir) {
    auto resolver = [dataDir](const net::LobbySettings& set) { return mpContentHash(dataDir, set); };
    dataDir_ = dataDir;
    if (host_) {
        host_->setContentResolver(resolver);
        host_->setTransferHandler([this](int peer, net::MsgType type, std::span<const std::uint8_t> d) { onHostTransfer(peer, type, d); });
    }
    if (join_) {
        join_->setContentResolver(resolver);
        join_->setTransferHandler([this](net::MsgType type, std::span<const std::uint8_t> d) { onJoinTransfer(type, d); });
    }
}

// --- the in-lobby file transfer (docs/multiplayer.md section 14) ------------------------------------------------

namespace {
bool filesDiffer(const net::LobbyPlayer& mine, const net::LobbySettings& set) {
    return set.contentHash != 0 && !set.loading() && mine.contentFor == set.contentHash && mine.content != set.contentHash;
}
}  // namespace

void NetConnect::onHostTransfer(int peer, net::MsgType type, std::span<const std::uint8_t> d) {
    const std::uint32_t session = net::xferSessionOf(d);
    for (auto& s : senders_)
        if (s->peer() == peer && s->session() == session) return s->onMessage(type, d, pollNow_);
    if (type != net::MsgType::XferRequest) return;
    net::XferRequest r;
    try {
        r = net::decodeXferRequest(d);
    } catch (const game::SaveError&) {
        return;
    }
    if (r.stage != 0 || session == 0) return;
    // A new transfer from this joiner (an older one from the same machine stops).
    senders_.erase(std::remove_if(senders_.begin(), senders_.end(), [&](const auto& s) { return s->peer() == peer; }), senders_.end());
    formats::TransferManifest offer = offer_;
    if (r.fingerprint != offerFp_ || offerFp_ == 0) {
        offer = {};
        offer.fingerprint = r.fingerprint;
        offer.refusal = "the host chose another map";
    }
    auto read = [](const formats::TransferEntry& e, std::vector<std::uint8_t>& out) {
        try {
            out = formats::readFile(e.hostPath);
        } catch (const std::exception&) {
            return false;
        }
        return true;
    };
    senders_.push_back(std::make_unique<net::FileSender>(*t_, peer, session, std::move(offer), read, pollNow_));
    SDL_Log("mp: sending files to %s (%s)", t_->peerName(peer).c_str(), senders_.back()->finished() ? senders_.back()->error().c_str() : "offer");
}

void NetConnect::onJoinTransfer(net::MsgType type, std::span<const std::uint8_t> d) {
    if (receiver_) receiver_->onMessage(type, d, pollNow_);
}

int NetConnect::activeSenders() const {
    int n = 0;
    for (const auto& s : senders_) n += !s->finished();
    return n;
}

bool NetConnect::canRequestFiles() const {
    if (!join_ || join_->state() != net::LobbyClient::State::InLobby || join_->you() < 0) return false;
    const net::LobbySettings& set = join_->lobby().set;
    if (set.transfer != net::XferAvail::Offer || !filesDiffer(join_->mine(), set)) return false;
    return !receiver_ || receiver_->state() == net::FileReceiver::State::Failed || receiver_->fingerprint() != set.contentHash;
}

void NetConnect::requestFiles(std::uint64_t nowMs) {
    if (!join_ || join_->you() < 0) return;
    const net::LobbySettings set = join_->lobby().set;
    if (set.contentHash == 0 || set.loading()) return;
    failedFp_ = 0;
    receiverSet_ = set;
    const std::uint64_t fp = set.contentHash;
    const bool mission = set.mode == net::LobbyMode::CoopCampaign;
    const std::string file = mission ? set.mission : set.map, campaignId = set.campaignId, dataDir = dataDir_;
    const std::string stage = mpDownloadStage(fp), final = mpDownloadPath(fp);
    if (stage.empty()) {
        last_ = {};
        last_.state = net::XferState::Failed;
        last_.error = "no folder for downloads";
        failedFp_ = fp;
        return;
    }
    net::FileReceiver::Hooks h;
    h.plan = [=](const formats::TransferManifest& offer, std::vector<bool>& want, std::string& refusal, bool& missing) {
        std::error_code ec;
        std::filesystem::remove_all(stage, ec);
        std::filesystem::create_directories(stage, ec);
        const formats::ContentManifest local = mpContent(dataDir, mission, file, campaignId);
        const formats::TransferPlan plan = formats::planTransfer(offer, local, dataDir, stage);
        want = plan.want;
        refusal = plan.refusal;
        missing = plan.missingOriginal;
        if (!plan.refusal.empty()) std::filesystem::remove_all(stage, ec);
        else SDL_Log("mp: getting %d file(s), %llu bytes, from the host", int(std::count(want.begin(), want.end(), true)),
                     static_cast<unsigned long long>(plan.wantBytes));
        return plan.refusal.empty();
    };
    h.store = [stage](const formats::TransferManifest& offer, int index, const std::vector<std::uint8_t>& bytes, std::string& error) {
        return formats::storeTransferFile(offer, index, bytes, stage, error);
    };
    h.commit = [=](std::string& error) {
        std::error_code ec;
        // The whole set: this machine's own original files + the received ones must give the host's fingerprint.
        const std::uint64_t got = mpContent(dataDir, mission, file, campaignId, stage).lobbyHash();
        if (got != fp) {
            std::filesystem::remove_all(stage, ec);
            error = "the received files do not match the host's (fingerprint " + hex(got) + ", host " + hex(fp) + ")";
            return false;
        }
        std::filesystem::remove_all(final, ec);
        std::string moveWhy;
        if (!safefs::movePath(stage, final, moveWhy)) {
            std::filesystem::remove_all(stage, ec);
            error = "cannot move the received files into place";
            return false;
        }
        SDL_Log("mp: received the host's files into %s", final.c_str());
        return true;
    };
    const std::uint32_t session = static_cast<std::uint32_t>((nowMs * 2654435761ull) ^ (fp >> 7) ^ reinterpret_cast<std::uintptr_t>(this)) | 1u;
    receiver_ = std::make_unique<net::FileReceiver>(*t_, join_->hostPeer(), fp, session, std::move(h), nowMs);
    receiverSeen_ = false;
    last_ = {};
    last_.state = net::XferState::Running;
}

NetConnect::Transfer NetConnect::transfer() const {
    if (fake_) return *fake_;
    return last_;
}

void NetConnect::pollTransfers(std::uint64_t nowMs) {
    if (host_) {
        if (host_->started()) {
            senders_.clear();
            return;
        }
        const net::LobbySettings& set = host_->state().set;
        if (set.contentHash != offerFp_) {
            // Another choice: what can be sent for it; transfers of the old one stop.
            for (auto& sd : senders_) sd->cancel("the host chose another map");
            senders_.clear();
            offerFp_ = set.contentHash;
            offer_ = {};
            net::XferAvail avail = net::XferAvail::Nothing;
            std::uint64_t bytes = 0;
            if (offerFp_ != 0 && !dataDir_.empty() && !set.loading()) {
                const bool mission = set.mode == net::LobbyMode::CoopCampaign;
                offer_ = formats::transferManifestOf(mpContent(dataDir_, mission, mission ? set.mission : set.map, set.campaignId), dataDir_, offerFp_);
                avail = offer_.refusal.empty() ? net::XferAvail::Offer : offer_.nothingToSend ? net::XferAvail::Nothing : net::XferAvail::Refused;
                bytes = offer_.sendBytes();
                if (avail == net::XferAvail::Refused) SDL_Log("mp: the files of this choice cannot be sent: %s", offer_.refusal.c_str());
            }
            if (avail != set.transfer || bytes != set.transferBytes) {
                host_->edit().set.transfer = avail;
                host_->edit().set.transferBytes = bytes;
                host_->changed(false);
            }
        }
        for (auto& sd : senders_) sd->poll(nowMs);
        for (auto it = senders_.begin(); it != senders_.end();) {
            if ((*it)->finished()) {
                SDL_Log("mp: transfer to %s %s", t_->peerName((*it)->peer()).c_str(),
                        (*it)->state() == net::FileSender::State::Done ? "done" : ("stopped: " + (*it)->error()).c_str());
                it = senders_.erase(it);
            } else {
                ++it;
            }
        }
        return;
    }
    if (!join_ || join_->state() != net::LobbyClient::State::InLobby || join_->you() < 0) return;
    const net::LobbySettings& set = join_->lobby().set;
    if (receiver_ && receiver_->fingerprint() != set.contentHash) {
        if (!receiver_->finished()) receiver_->cancel("the host chose another map");
        receiver_.reset();
        last_ = {};
    }
    if (!receiver_ && set.autoSendFiles && set.transfer == net::XferAvail::Offer && failedFp_ != set.contentHash && filesDiffer(join_->mine(), set))
        requestFiles(nowMs);
    if (receiver_) {
        receiver_->poll(nowMs);
        const auto st = receiver_->state();
        const bool fresh = !receiverSeen_;  // (it may have finished in a message handler, not in poll)
        if (receiver_->finished()) receiverSeen_ = true;
        last_.progress = receiver_->progress();
        last_.done = receiver_->doneBytes();
        last_.total = receiver_->totalBytes();
        if (st == net::FileReceiver::State::Done) {
            last_.state = net::XferState::Done;
            if (fresh) join_->recheckContent();  // fingerprint again (with the download folder): the verdict turns OK
        } else if (st == net::FileReceiver::State::Failed) {
            last_.state = receiver_->missingOriginal() ? net::XferState::MissingOriginal : net::XferState::Failed;
            last_.error = receiver_->error();
            if (fresh) {
                failedFp_ = receiver_->fingerprint();
                SDL_Log("mp: file transfer failed: %s", last_.error.c_str());
            }
        } else {
            last_.state = net::XferState::Running;
        }
    }
    // This machine's row tells everybody (the host's view of the row shows the same progress).
    net::LobbyPlayer& mine = join_->mine();
    const Transfer cur = transfer();
    const std::uint8_t pct = static_cast<std::uint8_t>(std::clamp(static_cast<int>(cur.progress * 100.0f), 0, 100));
    if (mine.xfer != cur.state || (mine.xferPct != pct && nowMs - rowSentAt_ >= 250)) {
        mine.xfer = cur.state;
        mine.xferPct = pct;
        rowSentAt_ = nowMs;
        join_->changed();
    }
}

bool NetConnect::hostStart(const std::string& dataDir, std::uint32_t seed) {
    if (!host_ || host_->started()) return false;
    const game::MpStart probe = net::startFromLobby(host_->state(), 1);
    if (!seed) seed = static_cast<std::uint32_t>(std::time(nullptr) ^ (steadyMs() << 8));
    return host_->start(seed, mpDataHash(dataDir, probe));
}

bool NetConnect::hostLoad(const std::string& path, std::string& error) {
    if (!host_ || host_->started()) return false;
    net::LobbyState& st = host_->edit();
    if (path.empty()) {
        if (beforeLoad_) st.set = *beforeLoad_;
        beforeLoad_.reset();
        st.loaded.reset();
        st.set.saveHash = 0;
        st.set.saveSeats.clear();
        for (net::LobbyPlayer& p : st.players) p.seat = -1;
        savePath_.clear();
        host_->changed(true);
        return true;
    }
    const MpSaveEntry e = readMpSave(path);
    if (!e.valid) {
        error = e.error;
        return false;
    }
    if (!beforeLoad_) beforeLoad_ = st.set;
    const game::MpStart& m = e.start;
    net::LobbySettings& t = st.set;
    t.mode = m.campaign() ? net::LobbyMode::CoopCampaign : m.humanSideCount() < m.humanCount() ? net::LobbyMode::CoopSkirmish : net::LobbyMode::Versus;
    if (m.campaign()) {
        t.mission = m.mission;
        t.campaignId = m.campaignId;
        t.missionSide = m.missionSide;
        t.coopMode = m.coopMode;
        if (t.missionTitle.empty() || t.mission != m.mission) t.missionTitle = m.mission;
    } else {
        if (t.map != m.map) t.mapTitle = m.map;
        t.map = m.map;
    }
    t.techLevel = m.techLevel;
    t.credits = m.startingCredits;
    t.unitCount = m.unitCount;
    t.worms = m.worms;
    t.difficulty = m.difficulty;
    t.crates = m.crates;
    t.rules = m.rules;
    t.gameSpeed = m.gameSpeed;
    t.inputDelay = static_cast<int>(m.inputDelay);
    t.adaptiveDelay = m.adaptiveDelay;
    t.pauses = m.pausesPerPlayer;
    t.leaverAi = m.leaverAi;
    t.pauseWho = m.pauseWho;
    t.pauseMaxSec = m.pauseMaxSec;
    t.pauseOrders = m.pauseOrders;
    t.dayNight = m.dayNight;
    t.saveHash = e.contentHash;
    t.saveTitle = e.meta.name.empty() ? e.file : e.meta.name;
    t.saveTick = m.startTick;
    t.saveSeats = net::savedSeatsOf(m);
    st.loaded = m;
    st.players[0].haveSave = true;
    savePath_ = path;
    // Computer rows: the saved game has its own computer players.
    for (int i = static_cast<int>(st.players.size()) - 1; i >= 1; --i)
        if (!st.players[static_cast<std::size_t>(i)].human) host_->removeRow(i);
    host_->changed(true);
    return true;
}

void NetConnect::leave() {
    if (left_ || started()) return;
    left_ = true;
    if (host_) host_->close();
    if (join_) join_->leave();
}

std::vector<std::string> NetConnect::statusLines() const {
    std::vector<std::string> out;
    if (host_) {
        const net::LobbyState& l = host_->state();
        const std::string what = l.set.mode == net::LobbyMode::CoopCampaign ? l.set.mission : l.set.map;
        out.push_back(online_ ? render::trf("Hosting %s online", what.c_str()) : render::trf("Hosting %s on UDP port %d", what.c_str(), static_cast<int>(port_)));
        if (!online_) {
            std::string addrs;
            for (const std::string& a : net::localAddresses()) addrs += (addrs.empty() ? "" : ", ") + a;
            out.push_back(render::trf("This computer: %s", addrs.empty() ? render::tr("(no network address)") : addrs.c_str()));
        }
        int humans = 0;
        for (const auto& p : l.players) humans += p.human;
        out.push_back(host_->autoStart > 0 ? render::trf("Players: %d / %d", humans, static_cast<int>(host_->autoStart)) : render::trf("Players: %d", humans));
        const auto& log = host_->log();
        for (std::size_t i = log.size() > 6 ? log.size() - 6 : 0; i < log.size(); ++i) out.push_back(trNet(log[i]));
        out.push_back(render::tr("Waiting for players... (Esc cancels)"));
    } else if (join_) {
        out.push_back(render::trf("Joining %s", address_.c_str()));
        if (join_->state() == net::LobbyClient::State::Connecting) out.push_back(render::tr("Connecting... (Esc cancels)"));
        else if (join_->state() == net::LobbyClient::State::InLobby)
            out.push_back(render::trf("Connected: %d in the lobby - waiting for the host to start (Esc cancels)", static_cast<int>(join_->lobby().players.size())));
        else if (join_->state() == net::LobbyClient::State::Started) out.push_back(render::tr("Starting..."));
    }
    if (online_) onlineStatusLines(*online_, inviteLink(), out);
    if (!error_.empty()) out.push_back(trNet(error_));
    return out;
}

std::unique_ptr<NetGame> NetConnect::takeGame(std::uint64_t nowMs) {
    auto g = std::make_unique<NetGame>();
    net::NetConfig cfg = host_ ? host_->config() : join_->config();
    cfg.ticksPerSecond = static_cast<std::uint32_t>(Settings::gameTicksPerSecond(cfg.start.gameSpeed));
    g->online = online_;
    // An online room is closed for joiners once the game runs (the server then keeps it for the others when the
    // host leaves mid-game: the mesh plays on through its relay).
    if (online_ && host_) {
        std::vector<std::uint8_t> houses;  // the final houses (the stats table counts them when the game starts)
        for (const game::MpPlayer& p : cfg.start.players)
            if (p.human && houses.size() < 8) houses.push_back(static_cast<std::uint8_t>(std::clamp(p.house, 0, 255)));
        online_->setRoomDetails(static_cast<std::uint8_t>(host_->state().set.mode), onlineRoomMap(host_->state().set), houses);
    }
    if (online_ && host_) online_->updateRoom(static_cast<int>(cfg.start.humanCount()), host_->state().set.maxPlayers, false);
    g->transport = std::move(t_);
    g->session = std::make_unique<net::NetSession>(*g->transport, cfg, nowMs);
    left_ = true;
    return g;
}

void NetConnect::abort(const std::string& reason) {
    if (join_) join_->abort(reason);
}

// --- headless --------------------------------------------------------------------------------

int runMpHeadless(const Options& o, const Settings& s, const std::string& dataDir, const std::string& reportDir) {
    const bool isHost = o.mpHost;
    const std::uint32_t ticks = o.ticks > 0 ? static_cast<std::uint32_t>(o.ticks) : 3000;
    const std::uint64_t timeoutMs = std::uint64_t(o.mpTimeout > 0 ? o.mpTimeout : 120) * 1000;
    const std::uint64_t rulesHash = mpRulesHash(dataDir);
    const char* role = isHost ? "host" : "join";
    auto fail = [&](const std::string& why) {
        std::printf("MP-RESULT role=%s status=error error=\"%s\"\n", role, why.c_str());
        std::fflush(stdout);
        return 1;
    };
    std::string err;
    std::unique_ptr<NetConnect> conn;
    std::unique_ptr<GameData> g;
    game::MpStart start;
    const std::uint64_t t0 = steadyMs();
    if (isHost) {
        net::LobbySettings set = lobbySettingsFrom(o, s, dataDir);
        if (set.mode == net::LobbyMode::CoopCampaign && set.missionSide < 0) return fail("cannot read the mission " + set.mission);
        net::LobbyPlayer me;
        me.name = o.mpName.empty() ? std::string("Host") : o.mpName;
        me.house = s.skirmishHouse;
        me.color = s.skirmishColour & 7;
        me.customRgb = std::uint32_t(s.customColour);
        conn = hostFromOptions(o, s, set, me, rulesHash, err);
        if (!conn) return fail(err);
        conn->attachContent(dataDir);
        net::LobbyHost& lh = *conn->lobbyHost();
        if (!o.mpLoad.empty() && !conn->hostLoad(o.mpLoad, err)) return fail("cannot load " + o.mpLoad + ": " + err);
        for (int a = 0; a < o.skirmishAi && o.mpLoad.empty(); ++a) lh.addComputer();
        lh.autoStart = std::clamp(o.mpPlayers, 2, 8);
        lh.autoSeed = o.seed ? o.seed : static_cast<std::uint32_t>(std::time(nullptr) ^ (steadyMs() << 8));
        lh.autoDataHash = mpDataHash(dataDir, net::startFromLobby(lh.state(), 1));
        for (const std::string& l : conn->statusLines()) SDL_Log("mp: %s", l.c_str());
    } else {
        conn = joinFromOptions(o, s, o.mpName.empty() ? "Joiner" : o.mpName, rulesHash, t0, err);
        if (!conn) return fail(err);
        conn->attachContent(dataDir);
        conn->lobbyClient()->autoReady = true;
        SDL_Log("mp: joining %s", o.mpJoin.c_str());
    }
    std::size_t logged = 0;
    bool roomShown = false;
    while (!conn->started()) {
        const std::uint64_t now = steadyMs();
        conn->poll(now);
        if (conn->failed()) return fail(conn->error());
        if (const net::InternetTransport* it = conn->online(); it && !roomShown && it->status() == net::InternetTransport::Status::Ready) {
            roomShown = true;  // (the integration test reads the code from here: tools/mp/online_test.py)
            std::printf("MP-ROOM role=%s code=%s region=%s server=%s\n", role, it->displayCode().c_str(), it->region().empty() ? "-" : it->region().c_str(),
                        it->server().c_str());
            std::fflush(stdout);
        }
        const auto lines = conn->statusLines();
        if (lines.size() != logged) {
            for (const std::string& l : lines) SDL_Log("mp: %s", l.c_str());
            logged = lines.size();
        }
        if (now - t0 > timeoutMs) return fail("timed out waiting (" + std::to_string(timeoutMs / 1000) + " s)");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    start = conn->start();
    try {
        g = std::make_unique<GameData>(loadGameData(dataDir, gameStartOf(start)));
    } catch (const std::exception& e) {
        if (!isHost) conn->abort(std::string("cannot load the game: ") + e.what());
        return fail(std::string("cannot load the game: ") + e.what());
    }
    if (!isHost && !mpCanStartWithLocalContent(dataDir, start)) {
        const std::uint64_t mine = mpDataHash(dataDir, start);
        const std::string why = "map / data mismatch: " + gameStartOf(start).map + " or its mission file differs (host " + hex(start.dataHash) +
                                    ", here " + hex(mine) + ")";
        conn->abort(why);
        return fail(why);
    }
    g->start.mp = start;
    auto game = conn->takeGame(steadyMs());
    net::NetSession& ns = *game->session;
    game->reportDir = reportDir;
    auto worldPtr = makeMpWorld(*g, start);
    game::World& w = *worldPtr;
    // A resumed save: every peer loads its own copy (found by the content hash) over the new World.
    std::vector<std::uint8_t> startWorld;
    std::uint32_t startWorldVersion = 0;
    if (start.saveHash) {
        std::string err2;
        if (!loadMpSaveWorld(w, conn->savePath(), startWorld, startWorldVersion, err2)) return fail("cannot load the saved game: " + err2);
    }
    const std::uint32_t endTick = start.startTick + ticks;
    const int side = ns.localSide();
    SDL_Log("mp: started as player %d (%s), side %d, ticks %u..%u, input delay %u%s, sync every %u%s", ns.localPlayer(),
            ns.playerName(ns.localPlayer()).c_str(), side, start.startTick, endTick, start.inputDelay, start.adaptiveDelay ? " (adaptive)" : "",
            start.syncEvery, start.campaign() ? (" - co-op mission " + start.mission).c_str() : "");
    int delayChanges = 0, declined = 0;
    std::uint32_t savedAt = 0, takeoverAt = 0;
    std::uint64_t savedHash = 0;
    // The replay of this game (--mp-replay FILE, else replays/ in the user data folder).
    auto writeReplay = [&]() -> std::string {
        if (o.mpReplay.empty() && !std::getenv("D2K_MP_REPLAY_DIR")) return {};  // (headless runs never fill the player's folder)
        game::Replay r = ns.replay();
        if (r.endTick == w.gameTicks()) r.endHash = game::worldSyncHash(w);
        r.startWorld = startWorld;
        r.startWorldVersion = startWorldVersion;
        r.title = gameStartOf(start).title;
        r.savedAt = static_cast<std::int64_t>(std::time(nullptr));
        std::string err2;
        const std::string path = writeReplayFile(r, err2, o.mpReplay);
        if (path.empty()) SDL_Log("mp: replay not written: %s", err2.c_str());
        return path;
    };
    std::uint32_t scripted = 0xFFFFFFFFu;
    std::uint64_t doneAt = 0, lastProgress = steadyMs(), resumeAt = 0;
    std::uint32_t lastTick = 0, pausedAtTick = 0;
    int pauses = 0, takeovers = 0;
    bool sharedSide = false;
    for (int p = 0; p < start.humanCount(); ++p)
        if (p != ns.localPlayer() && start.sideOf(p) == side) sharedSide = true;
    std::uint64_t waitNs = 0, waitFrom = 0;
    for (;;) {
        const std::uint64_t now = steadyMs();
        const auto sampled = SDL_GetTicksNS();
        if (waitFrom) waitNs += sampled - waitFrom;
        ns.poll(now);
        waitFrom = w.gameTicks() < endTick && ns.state() == net::NetSession::State::Running &&
                   !ns.paused() && !ns.saveDue() && !ns.canTick(w) ? sampled : 0;
        game->sampleFrame(w.gameTicks(), waitNs);
        int ran = 0;
        if (o.mpLeave > 0 && w.gameTicks() >= static_cast<std::uint32_t>(o.mpLeave) && ns.state() == net::NetSession::State::Running) {
            // --mp-leave T: this player leaves; the others play on (the mesh: also when this is the host).
            const std::uint32_t at = w.gameTicks();
            ns.leave(now);
            while (!ns.leaveDone(steadyMs())) {
                ns.poll(steadyMs());
                ns.flush(steadyMs());
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const std::string rp = writeReplay();
            std::printf("MP-RESULT role=%s status=left player=%d side=%d ticks=%u hash=%016llx replay=\"%s\"\n", role, ns.localPlayer(), side, at,
                        static_cast<unsigned long long>(game::worldSyncHash(w)), rp.c_str());
            std::fflush(stdout);
            return 0;
        }
        while (ran < 20 && w.gameTicks() < endTick && ns.canTick(w)) {
            if (scripted != w.gameTicks()) {
                scripted = w.gameTicks();
                // Co-op partners on one side: the second player issues the partner script (game/save_check).
                if (sharedSide && ns.localPlayer() > 0) game::coopPartnerOrders(w, side, w.gameTicks());
                else if (side == start.coopPartnerSide()) game::mpScriptedOrders(w, side, w.gameTicks());  // own base: MCV first
                else if (start.campaign()) game::scriptedOrders(w, side, w.gameTicks());
                else game::mpScriptedOrders(w, side, w.gameTicks());
            }
            if (o.mpSabotage > 0 && w.gameTicks() + 1 == static_cast<std::uint32_t>(o.mpSabotage)) {
                const game::Side& sd = w.sides()[static_cast<std::size_t>(side)];
                for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
                    const game::Unit& u = sd.units[static_cast<std::size_t>(i)];
                    if (w.unitTemplate(u).specialBehavior != game::behaviour::kNone) continue;
                    ns.sabotageNextTick(game::World::Order{game::World::Order::Move, side, i,
                                                           u.blockFromX + (u.blockFromX < w.width() / 2 ? 6 : -6), u.blockFromY});
                    SDL_Log("mp: sabotage - one extra local order at tick %d", o.mpSabotage);
                    break;
                }
            }
            if (o.mpPauseTest > 0 && w.gameTicks() == static_cast<std::uint32_t>(o.mpPauseTest)) ns.requestPause();
            if (o.mpSurrender > 0 && w.gameTicks() == static_cast<std::uint32_t>(o.mpSurrender)) ns.surrender();
            if (o.mpSave > 0 && w.gameTicks() == static_cast<std::uint32_t>(o.mpSave)) ns.requestSave();
            ns.collect(w);
            game->measuredStep(w);
            ++ran;
        }
        ns.flush(now);
        for (const net::NetEvent& e : ns.takeEvents()) {
            if (e.kind == net::NetEvent::Kind::PlayerLeft || e.kind == net::NetEvent::Kind::PlayerDropped)
                SDL_Log("mp: %s %s%s%s", ns.playerName(e.player).c_str(), e.kind == net::NetEvent::Kind::PlayerLeft ? "left" : "was dropped",
                        e.text.empty() ? "" : ": ", e.text.c_str());
            else if (e.kind == net::NetEvent::Kind::Desync) SDL_Log("mp: DESYNC - %s", e.text.c_str());
            else if (e.kind == net::NetEvent::Kind::Ended) SDL_Log("mp: game over - %s", e.text.c_str());
            else if (e.kind == net::NetEvent::Kind::Paused) {
                ++pauses;
                pausedAtTick = w.gameTicks();
                SDL_Log("mp: paused by %s after tick %u", ns.playerName(e.player).c_str(), w.gameTicks());
                if (e.player == ns.localPlayer()) resumeAt = now + 300;
            } else if (e.kind == net::NetEvent::Kind::Resumed) SDL_Log("mp: resumed by %s at tick %u", ns.playerName(e.player).c_str(), w.gameTicks());
            else if (e.kind == net::NetEvent::Kind::AiTakeover) {
                ++takeovers;
                SDL_Log("mp: the computer player takes over side %d at tick %u", e.side, w.gameTicks());
                takeoverAt = static_cast<std::uint32_t>(e.x);
            } else if (e.kind == net::NetEvent::Kind::Surrendered) SDL_Log("mp: side %d surrendered at tick %u", e.side, w.gameTicks());
            else if (e.kind == net::NetEvent::Kind::DelayChanged) {
                ++delayChanges;
                SDL_Log("mp: input delay %d ticks from tick %d", e.x, e.y);
            } else if (e.kind == net::NetEvent::Kind::PauseRequested) {
                SDL_Log("mp: %s asks for a pause (tick %d)", ns.playerName(e.player).c_str(), e.x);
                if (o.mpVote == "yes" || o.mpVote == "no") ns.votePause(o.mpVote == "yes");
            } else if (e.kind == net::NetEvent::Kind::PauseDeclined) {
                ++declined;
                SDL_Log("mp: the pause was declined (tick %d)", e.x);
            } else if (e.kind == net::NetEvent::Kind::SaveGame) {
                // Every peer writes the same save after the same tick (saves/mp, the same file name everywhere).
                game::SaveMeta meta = saveMetaOf(gameStartOf(start), side);
                meta.savedAt = static_cast<std::int64_t>(std::time(nullptr));
                meta.gameTicks = w.gameTicks();
                meta.name = "Multiplayer - " + gameStartOf(start).map;
                const game::MpStart resume = ns.resumeStart();
                std::string err2;
                const auto file = game::writeSaveFile(meta, w);
                const std::string path = writeMpSave(resume, file, err2);
                savedAt = w.gameTicks();
                savedHash = game::mpSaveContentHash(resume, game::saveWorldState(w));
                SDL_Log("mp: saved after tick %u (asked by %s): %s", savedAt, ns.playerName(e.player).c_str(), path.empty() ? err2.c_str() : path.c_str());
                ns.saveDone();
            }
        }
        if (resumeAt && now >= resumeAt) {
            ns.requestResume();
            resumeAt = 0;
        }
        if (w.gameTicks() != lastTick || ns.paused()) {
            lastTick = w.gameTicks();
            lastProgress = now;
            if (lastTick % 1000 == 0 && !ns.paused()) SDL_Log("mp: tick %u", lastTick);
        }
        if (ns.state() == net::NetSession::State::Desync) {
            const net::DesyncReport& r = *ns.desync();
            const std::string dir = net::writeDesyncReport(r, reportDir);
            std::printf("MP-RESULT role=%s status=desync tick=%u stopped=%u detail=\"%s\" report=\"%s\"\n", role, r.tick, w.gameTicks(),
                        r.detail.c_str(), dir.c_str());
            std::fflush(stdout);
            const std::uint64_t until = steadyMs() + 1500;
            while (steadyMs() < until) {
                ns.poll(steadyMs());
                ns.flush(steadyMs());
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return 2;
        }
        if (ns.state() == net::NetSession::State::Ended) return fail(ns.endReason());
        if (w.gameTicks() >= endTick) {
            // Finished: stay until the others have our batches and the last hash was compared (max 5 s).
            if (doneAt == 0) doneAt = now;
            const std::uint32_t lastSync = endTick - endTick % std::max<std::uint32_t>(1, start.syncEvery);
            bool compared = true;
            for (int p = 0; p < start.humanCount(); ++p)
                if (p != ns.localPlayer() && !ns.leftGame(p) && ns.received(p) < endTick) compared = false;
            if ((ns.peersHave(endTick) && compared && now - doneAt > 1000) || now - doneAt > 5000) {
                // Co-op own base: how many buildings player 2's side has (its MCV deployed: >= 1).
                const int partner = start.coopPartnerSide();
                int partnerBuildings = -1;
                if (partner >= 0) {
                    partnerBuildings = 0;
                    const game::Side& ps = w.sides()[static_cast<std::size_t>(partner)];
                    for (int i = ps.firstBuilding; i != -1; i = ps.nextObject(i)) ++partnerBuildings;
                }
                const std::string rp = writeReplay();
                std::printf("MP-RESULT role=%s status=ok player=%d side=%d ticks=%u hash=%016llx checks=%d last_sync=%u sync_hash=%016llx "
                            "pauses=%d paused_at=%u takeovers=%d takeover_at=%u mode=%s partner_buildings=%d delay=%u delay_changes=%d "
                            "declined=%d saved_at=%u save_hash=%016llx start_tick=%u replay=\"%s\" path=%s relayed=%llu direct=%llu\n",
                            role, ns.localPlayer(), side, w.gameTicks(), static_cast<unsigned long long>(game::worldSyncHash(w)), ns.syncChecks(),
                            lastSync, static_cast<unsigned long long>(ns.hashAt(lastSync)), pauses, pausedAtTick, takeovers, takeoverAt,
                            start.campaign() ? (partner >= 0 ? "campaign-own" : "campaign")
                                             : start.humanSideCount() < start.humanCount() ? "coop" : "versus",
                            partnerBuildings, ns.inputDelay(), delayChanges, declined, savedAt, static_cast<unsigned long long>(savedHash),
                            start.startTick, rp.c_str(), game->online ? game->online->pathSummary().c_str() : "lan",
                            static_cast<unsigned long long>(game->online ? game->online->relayedBytes() : 0),
                            static_cast<unsigned long long>(game->online ? game->online->directBytes() : 0));
                std::fflush(stdout);
                return 0;
            }
        } else if (now - lastProgress > timeoutMs) {
            return fail("no progress for " + std::to_string(timeoutMs / 1000) + " s at tick " + std::to_string(w.gameTicks()) + " (waiting for " +
                        ns.waitingFor(now) + ")");
        }
        if (ran == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}  // namespace d2k::platform
