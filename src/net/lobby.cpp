// The multiplayer lobby (net/lobby.hpp, docs/multiplayer.md "Phase C").

#include "net/lobby.hpp"

#include "net/protocol.hpp"

#include <algorithm>
#include <cstdio>

namespace d2k::net {

using game::SaveError;
using game::SaveReader;
using game::SaveWriter;

namespace {

constexpr std::uint64_t kStateEveryMs = 500;   // host -> clients keep-alive
constexpr std::uint64_t kClientEveryMs = 300;  // client -> host keep-alive
constexpr std::uint64_t kHostDropMs = 8000;    // a client silent this long leaves the lobby
constexpr std::uint64_t kClientLostMs = 10000; // the host silent this long: the lobby is gone
constexpr std::uint64_t kPendingMs = 1500;     // a local row change wins over older host states

SaveWriter header(MsgType t) {
    SaveWriter w;
    w.u32(kNetMagic);
    w.u8(static_cast<std::uint8_t>(t));
    return w;
}
SaveReader body(std::span<const std::uint8_t> d, MsgType t) {
    SaveReader r(d);
    if (r.u32() != kNetMagic || r.u8() != static_cast<std::uint8_t>(t)) throw SaveError("net: unexpected message");
    return r;
}

std::string clip(std::string s, std::size_t n) {
    if (s.size() > n) s.resize(n);
    return s;
}

void writeRow(SaveWriter& w, const LobbyPlayer& p) {
    w.u8(p.human ? 1 : 0);
    w.str(clip(p.name, 32));
    w.u8(static_cast<std::uint8_t>(p.house));
    w.u8(static_cast<std::uint8_t>(p.color));
    w.u32(p.customRgb & 0xFFFFFF);
    w.u8(static_cast<std::uint8_t>(p.team));
    w.i32(p.spawn);
    w.u8(p.ready ? 1 : 0);
    w.i32(p.seat);
    w.u8(p.haveSave ? 1 : 0);
    w.u8(p.briefDone ? 1 : 0);
    w.u8(p.movieDone ? 1 : 0);
    w.u64(p.content);
    w.u64(p.contentFor);
    w.u8(static_cast<std::uint8_t>(p.files));
    w.u8(static_cast<std::uint8_t>(p.xfer));
    w.u8(p.xferPct);
}

LobbyPlayer readRow(SaveReader& r) {
    LobbyPlayer p;
    p.human = r.u8() != 0;
    p.name = clip(r.str(), 32);
    p.house = r.u8();  // 0..2, or 3 / 6 for the co-op partner's free choice (Emperor / Mercenaries)
    if (!game::coopFreeHouseValid(p.house)) p.house = std::clamp(p.house, 0, 2);
    p.color = r.u8() & 7;
    p.customRgb = r.u32() & 0xFFFFFF;
    p.team = std::clamp<int>(r.u8(), 0, 4);
    p.spawn = std::clamp(r.i32(), -1, 7);
    p.ready = r.u8() != 0;
    p.seat = std::clamp(r.i32(), -1, 7);
    p.haveSave = r.u8() != 0;
    p.briefDone = r.u8() != 0;
    p.movieDone = r.u8() != 0;
    p.content = r.u64();
    p.contentFor = r.u64();
    p.files = static_cast<FilesState>(std::min<int>(r.u8(), 3));
    p.xfer = static_cast<XferState>(std::min<int>(r.u8(), 4));
    p.xferPct = std::min<std::uint8_t>(r.u8(), 100);
    return p;
}

int humans(const LobbyState& s) {
    int n = 0;
    for (const LobbyPlayer& p : s.players) n += p.human;
    return n;
}

}  // namespace

// --- messages ------------------------------------------------------------------------------

std::vector<std::uint8_t> encodeLobbyState(const LobbyState& s, int yourRow, std::uint32_t yourChatAck) {
    SaveWriter w = header(MsgType::LobbyState);
    w.i32(yourRow);
    w.u32(yourChatAck);
    w.u32(s.version);
    w.u8(s.briefPhase ? 1 : 0);
    w.u8(s.moviePhase ? 1 : 0);
    const LobbySettings& t = s.set;
    w.u8(static_cast<std::uint8_t>(t.mode));
    w.str(t.map);
    w.str(t.mapTitle);
    w.u8(static_cast<std::uint8_t>(t.maxPlayers));
    w.u64(t.contentHash);
    w.u8(static_cast<std::uint8_t>(t.transfer));
    w.u64(t.transferBytes);
    w.u8(t.autoSendFiles ? 1 : 0);
    w.str(t.mission);
    w.str(t.missionTitle);
    w.str(t.campaignId);
    w.i32(t.missionSide);
    w.i32(t.allySide);
    w.u8(static_cast<std::uint8_t>(t.missionHouse));
    w.u8(static_cast<std::uint8_t>(t.allyHouse));
    w.u8(static_cast<std::uint8_t>(t.coopMode));
    w.u8(t.coopAvail);
    for (std::uint8_t r : t.coopReason) w.u8(r);
    w.i32(t.coopReasonArg);
    w.i32(t.partnerSide);
    w.i32(t.spawnX);
    w.i32(t.spawnY);
    w.u8(t.usedColours);
    w.i32(t.techLevel);
    w.u32(t.credits);
    w.i32(t.unitCount);
    w.i32(t.worms);
    w.i32(t.difficulty);
    w.u8(t.crates ? 1 : 0);
    w.u8(t.briefing ? 1 : 0);
    w.u8(t.partnerHouseFree ? 1 : 0);
    w.u8(static_cast<std::uint8_t>(t.cutscenes));
    w.u32(t.rules);
    w.i32(t.gameSpeed);
    w.i32(t.inputDelay);
    w.i32(t.pauses);
    w.u8(t.leaverAi ? 1 : 0);
    w.u8(t.adaptiveDelay ? 1 : 0);
    w.u8(static_cast<std::uint8_t>(t.pauseWho));
    w.i32(t.pauseMaxSec);
    w.u8(t.pauseOrders ? 1 : 0);
    w.u8(t.dayNight);
    w.u64(t.saveHash);
    w.str(clip(t.saveTitle, 96));
    w.u32(t.saveTick);
    w.u8(static_cast<std::uint8_t>(std::min<std::size_t>(t.saveSeats.size(), game::kMaxSides)));
    for (std::size_t i = 0; i < t.saveSeats.size() && i < static_cast<std::size_t>(game::kMaxSides); ++i) {
        const LobbySavedSeat& q = t.saveSeats[i];
        w.str(clip(q.name, 32));
        w.u8(q.human ? 1 : 0);
        w.u8(static_cast<std::uint8_t>(q.side));
        w.u8(static_cast<std::uint8_t>(q.house));
        w.u8(static_cast<std::uint8_t>(q.color));
    }
    w.u8(static_cast<std::uint8_t>(s.players.size()));
    for (const LobbyPlayer& p : s.players) writeRow(w, p);
    w.u8(static_cast<std::uint8_t>(s.chat.size()));
    for (const LobbyChatLine& c : s.chat) {
        w.str(clip(c.name, 32));
        w.str(clip(c.text, 160));
    }
    return std::move(w.data());
}

LobbyStateMsg decodeLobbyState(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::LobbyState);
    LobbyStateMsg m;
    m.you = r.i32();
    m.chatAck = r.u32();
    LobbyState& s = m.state;
    s.version = r.u32();
    s.briefPhase = r.u8() != 0;
    s.moviePhase = r.u8() != 0;
    LobbySettings& t = s.set;
    const int mode = r.u8();
    if (mode > 2) throw SaveError("lobby: bad mode");
    t.mode = static_cast<LobbyMode>(mode);
    t.map = r.str();
    t.mapTitle = r.str();
    t.maxPlayers = std::clamp<int>(r.u8(), 1, kLobbyMaxRows);
    t.contentHash = r.u64();
    t.transfer = static_cast<XferAvail>(std::min<int>(r.u8(), 2));
    t.transferBytes = r.u64();
    t.autoSendFiles = r.u8() != 0;
    t.mission = r.str();
    t.missionTitle = r.str();
    t.campaignId = r.str();
    t.missionSide = r.i32();
    t.allySide = r.i32();
    t.missionHouse = r.u8();
    t.allyHouse = r.u8();
    t.coopMode = static_cast<game::CoopMode>(std::min<int>(r.u8(), game::kCoopModes - 1));
    t.coopAvail = r.u8();
    for (std::uint8_t& x : t.coopReason) x = r.u8();
    t.coopReasonArg = r.i32();
    t.partnerSide = r.i32();
    t.spawnX = r.i32();
    t.spawnY = r.i32();
    t.usedColours = r.u8();
    t.techLevel = r.i32();
    t.credits = r.u32();
    t.unitCount = r.i32();
    t.worms = r.i32();
    t.difficulty = r.i32();
    t.crates = r.u8() != 0;
    t.briefing = r.u8() != 0;
    t.partnerHouseFree = r.u8() != 0;
    t.cutscenes = static_cast<game::CoopCutscenes>(std::min<int>(r.u8(), 2));
    t.rules = r.u32();
    t.gameSpeed = r.i32();
    t.inputDelay = r.i32();
    t.pauses = r.i32();
    t.leaverAi = r.u8() != 0;
    t.adaptiveDelay = r.u8() != 0;
    t.pauseWho = r.u8() ? game::PauseWho::Consent : game::PauseWho::Anyone;
    t.pauseMaxSec = std::clamp(r.i32(), 0, 3600);
    t.pauseOrders = r.u8() != 0;
    t.dayNight = std::min<std::uint8_t>(r.u8(), game::kDayNightDawn);
    t.saveHash = r.u64();
    t.saveTitle = clip(r.str(), 96);
    t.saveTick = r.u32();
    const int seats = r.u8();
    if (seats > game::kMaxSides) throw SaveError("lobby: bad saved seats");
    for (int i = 0; i < seats; ++i) {
        LobbySavedSeat q;
        q.name = clip(r.str(), 32);
        q.human = r.u8() != 0;
        q.side = r.u8() & 7;
        q.house = r.u8();
        q.color = r.u8() & 7;
        t.saveSeats.push_back(std::move(q));
    }
    const int n = r.u8();
    if (n < 1 || n > kLobbyMaxRows) throw SaveError("lobby: bad player count");
    for (int i = 0; i < n; ++i) s.players.push_back(readRow(r));
    const int c = r.u8();
    for (int i = 0; i < c; ++i) {
        LobbyChatLine l;
        l.name = r.str();
        l.text = r.str();
        s.chat.push_back(std::move(l));
    }
    if (!r.atEnd()) throw SaveError("lobby: trailing data");
    if (m.you >= n) m.you = -1;
    return m;
}

std::vector<std::uint8_t> encodeLobbyClient(const LobbyClientMsg& m) {
    SaveWriter w = header(MsgType::LobbyClient);
    writeRow(w, m.row);
    w.u32(m.seenVersion);
    w.u32(m.chatBase);
    w.u8(static_cast<std::uint8_t>(std::min<std::size_t>(m.chat.size(), 8)));
    for (std::size_t i = 0; i < m.chat.size() && i < 8; ++i) w.str(clip(m.chat[i], 160));
    return std::move(w.data());
}

LobbyClientMsg decodeLobbyClient(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::LobbyClient);
    LobbyClientMsg m;
    m.row = readRow(r);
    m.row.human = true;
    m.seenVersion = r.u32();
    m.chatBase = r.u32();
    const int n = r.u8();
    for (int i = 0; i < n; ++i) m.chat.push_back(clip(r.str(), 160));
    if (!r.atEnd()) throw SaveError("lobby: trailing data");
    return m;
}

std::vector<std::uint8_t> encodeQuery() {
    SaveWriter w = header(MsgType::Query);
    w.u32(kNetProtocol);
    return std::move(w.data());
}

std::vector<std::uint8_t> encodeBeacon(const LanGame& g) {
    SaveWriter w = header(MsgType::Beacon);
    w.u32(g.protocol);
    w.u16(g.port);
    w.str(clip(g.host, 32));
    w.str(clip(g.title, 64));
    w.u8(static_cast<std::uint8_t>(g.mode));
    w.u8(static_cast<std::uint8_t>(g.players));
    w.u8(static_cast<std::uint8_t>(g.maxPlayers));
    return std::move(w.data());
}

LanGame decodeBeacon(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::Beacon);
    LanGame g;
    g.protocol = r.u32();
    g.port = r.u16();
    g.host = clip(r.str(), 32);
    g.title = clip(r.str(), 64);
    const int mode = r.u8();
    g.mode = static_cast<LobbyMode>(std::min(mode, 2));
    g.players = r.u8();
    g.maxPlayers = r.u8();
    return g;
}

// --- the lobby as a game start ---------------------------------------------------------------

std::uint32_t rowRgb(const LobbyPlayer& p) { return p.customRgb ? p.customRgb : formats::presetRgb(p.color); }

bool colourFree(const LobbyState& s, int row, int c) {
    if (s.set.mode == LobbyMode::CoopCampaign) return !((s.set.usedColours >> (c & 7)) & 1);  // a mission's own colours are taken
    if (s.set.mode != LobbyMode::Versus) return true;  // co-op: the partners share the host's side colour
    for (int i = 0; i < static_cast<int>(s.players.size()); ++i) {
        const LobbyPlayer& o = s.players[static_cast<std::size_t>(i)];
        if (i == row || !o.human) continue;
        if (o.customRgb ? formats::colourDistance(formats::presetRgb(c), o.customRgb) < formats::kMinColourDistance : o.color == c) return false;
    }
    return true;
}

formats::ColourVerdict colourVerdict(const LobbyState& s, int row, std::uint32_t rgb) {
    std::vector<std::uint32_t> others;
    if (s.set.mode == LobbyMode::CoopCampaign) {
        for (int c = 0; c < 8; ++c)
            if ((s.set.usedColours >> c) & 1) others.push_back(formats::presetRgb(c));
    } else if (s.set.mode == LobbyMode::Versus) {
        for (int i = 0; i < static_cast<int>(s.players.size()); ++i)
            if (i != row && s.players[static_cast<std::size_t>(i)].human) others.push_back(rowRgb(s.players[static_cast<std::size_t>(i)]));
    }
    return formats::checkCustomColour(rgb, others);
}

int firstFreeColour(const LobbyState& s, int row) {
    static constexpr int kColours[6] = {0, 1, 2, 3, 5, 6};  // (as the Skirmish page: 4 and 7 the AI skips)
    for (int c : kColours)
        if (colourFree(s, row, c)) return c;
    return 0;
}

std::vector<LobbySavedSeat> savedSeatsOf(const game::MpStart& resume) {
    std::vector<LobbySavedSeat> out;
    for (int i = 0; i < static_cast<int>(resume.players.size()); ++i) {
        const game::MpPlayer& p = resume.players[static_cast<std::size_t>(i)];
        out.push_back({p.name, p.human, resume.sideOf(i), p.house, p.color});
    }
    return out;
}

std::vector<int> lobbySeats(const LobbyState& s) {
    std::vector<int> seat(s.players.size(), -1);
    const auto& seats = s.set.saveSeats;
    std::vector<bool> taken(seats.size(), false);
    for (std::size_t i = 0; i < s.players.size(); ++i) {
        const int want = s.players[i].seat;
        if (!s.players[i].human || want < 0 || want >= static_cast<int>(seats.size()) || !seats[static_cast<std::size_t>(want)].human ||
            taken[static_cast<std::size_t>(want)])
            continue;
        seat[i] = want;
        taken[static_cast<std::size_t>(want)] = true;
    }
    for (std::size_t i = 0; i < s.players.size(); ++i) {
        if (!s.players[i].human || seat[i] >= 0) continue;
        for (std::size_t k = 0; k < seats.size(); ++k)
            if (seats[k].human && !taken[k]) {
                seat[i] = static_cast<int>(k);
                taken[k] = true;
                break;
            }
    }
    return seat;
}

game::MpStart startFromLobby(const LobbyState& s, std::uint32_t seed) {
    const LobbySettings& t = s.set;
    if (t.loading() && s.loaded) {
        // A saved game: its start as saved (map, sides, rules, the tick); the lobby rows take its human seats,
        // a seat nobody takes is absent (its side goes to the computer when the game resumes, or idles).
        game::MpStart m = *s.loaded;
        m.saveHash = t.saveHash;
        const std::vector<int> seat = lobbySeats(s);
        for (game::MpPlayer& p : m.players)
            if (p.human) p.absent = true;
        for (std::size_t i = 0; i < s.players.size(); ++i) {
            if (seat[i] < 0) continue;
            game::MpPlayer& p = m.players[static_cast<std::size_t>(seat[i])];
            p.name = s.players[i].name.empty() ? p.name : s.players[i].name;
            p.absent = false;
            p.peer = seat[i];
        }
        (void)seed;
        return m;
    }
    game::MpStart m;
    const bool campaign = t.mode == LobbyMode::CoopCampaign;
    m.map = campaign ? t.mission : t.map;
    // The co-op mode as played: one the mission offers (else shared).
    game::CoopMode coop = game::CoopMode::Shared;
    if (campaign) {
        m.mission = t.mission;
        m.campaignId = t.campaignId;
        m.missionSide = t.missionSide;
        if (t.takeAlly() && t.coopOffers(game::CoopMode::Ally)) coop = game::CoopMode::Ally;
        if (t.ownBase() && t.coopOffers(game::CoopMode::OwnBase) && t.partnerSide != t.missionSide) {
            coop = game::CoopMode::OwnBase;
            m.coopSpawnX = t.spawnX;
            m.coopSpawnY = t.spawnY;
        }
        m.coopMode = coop;
    }
    m.seed = seed;
    int k = 0;
    const LobbyPlayer* first = nullptr;
    for (const LobbyPlayer& p : s.players) {
        if (!p.human) continue;
        if (!first) first = &p;
        game::MpPlayer q;
        q.name = p.name.empty() ? "Player " + std::to_string(k + 1) : p.name;
        q.human = true;
        q.peer = k;
        q.house = t.mode == LobbyMode::CoopCampaign ? p.house : std::clamp(p.house, 0, 3);  // Emperor is also playable in skirmish
        q.color = p.color;
        q.customRgb = p.customRgb;
        q.team = p.team;
        q.spawn = p.spawn;
        if (t.mode == LobbyMode::Versus) {
            q.side = k;
        } else if (t.mode == LobbyMode::CoopSkirmish) {
            q.side = 0;  // shared command: the host's row picks the side's house, colour, team and start
            q.house = first->house;
            q.color = first->color;
            q.customRgb = first->customRgb;
            q.team = first->team;
            q.spawn = first->spawn;
        } else {
            q.side = t.missionSide;
            q.house = t.missionHouse;
            if (k == 1 && coop == game::CoopMode::Ally) {
                q.side = t.allySide;
                q.house = t.allyHouse;
            } else if (k == 1 && coop == game::CoopMode::OwnBase) {
                q.side = t.partnerSide;  // the row's house (Atreides / Harkonnen / Ordos) and colour
                q.house = t.partnerHouseFree ? game::coopFreeHouse(p.house) : game::coopDefaultHouse(t.missionHouse);
                q.color = game::coopPartnerColour(t.usedColours, p.color);  // never a colour of a mission side
                q.customRgb = p.customRgb;  // (World::coopAddPartner keeps it when no mission side shows a close one)
            }
            q.team = 0;
            q.spawn = -1;
        }
        m.players.push_back(std::move(q));
        ++k;
    }
    if (!campaign)
        for (const LobbyPlayer& p : s.players) {
            if (p.human || static_cast<int>(m.players.size()) >= game::kMaxSides) continue;
            game::MpPlayer q;
            q.name = p.name.empty() ? "Computer" : p.name;
            q.human = false;
            q.team = p.team;
            m.players.push_back(std::move(q));
        }
    m.techLevel = t.techLevel;
    m.startingCredits = t.credits;
    m.unitCount = t.unitCount;
    m.worms = t.worms;
    m.difficulty = std::clamp(t.difficulty, 0, 2);
    m.crates = t.crates;
    m.rules = t.rules;
    m.cutscenes = campaign ? t.cutscenes : game::CoopCutscenes::Off;
    m.gameSpeed = t.gameSpeed;
    m.inputDelay = static_cast<std::uint32_t>(std::clamp(t.inputDelay, 1, 60));
    m.pausesPerPlayer = t.pauses < 0 ? game::kUnlimitedPauses : t.pauses;
    m.leaverAi = t.leaverAi;
    m.adaptiveDelay = t.adaptiveDelay;
    // The pause rules apply with the tactical pause; the shared pause is anyone's, unlimited in length, no orders.
    const bool tactical = (t.rules & game::mp_rules::kTacticalPause) != 0;
    m.pauseWho = tactical ? t.pauseWho : game::PauseWho::Anyone;
    m.pauseMaxSec = tactical ? std::max(0, t.pauseMaxSec) : 0;
    m.pauseOrders = tactical && t.pauseOrders;
    m.dayNight = std::min<std::uint8_t>(t.dayNight, game::kDayNightDawn);
    return m;
}

bool briefingComplete(const LobbyState& s) {
    if (!s.briefPhase) return false;
    for (const LobbyPlayer& p : s.players)
        if (p.human && !p.briefDone) return false;
    return true;
}

bool moviesComplete(const LobbyState& s) {
    if (!s.moviePhase) return false;
    for (const LobbyPlayer& p : s.players)
        if (p.human && !p.movieDone) return false;
    return true;
}

std::vector<std::string> moviesWaitingFor(const LobbyState& s) {
    std::vector<std::string> out;
    for (const LobbyPlayer& p : s.players)
        if (p.human && !p.movieDone) out.push_back(p.name);
    return out;
}

std::vector<std::string> briefingWaitingFor(const LobbyState& s) {
    std::vector<std::string> out;
    for (const LobbyPlayer& p : s.players)
        if (p.human && !p.briefDone) out.push_back(p.name);
    return out;
}

int firstFilesProblem(const LobbyState& s, FilesState* what) {
    if (s.set.contentHash == 0 || s.set.loading()) return -1;
    for (std::size_t i = 1; i < s.players.size(); ++i) {
        const LobbyPlayer& p = s.players[i];
        if (!p.human || p.files == FilesState::Same || p.files == FilesState::Different) continue;
        if (what) *what = p.files;
        return static_cast<int>(i);
    }
    return -1;
}

std::string contentKey(const LobbySettings& s) {
    return std::to_string(static_cast<int>(s.mode)) + "|" + s.map + "|" + s.mission + "|" + s.campaignId + "|" + std::to_string(s.contentHash);
}

std::string lobbyBlocker(const LobbyState& s) {
    const LobbySettings& t = s.set;
    const int h = humans(s), rows = static_cast<int>(s.players.size());
    if (h < 2) return "waiting for another player to join";
    if (!t.loading()) {
        FilesState what = FilesState::Same;
        if (const int row = firstFilesProblem(s, &what); row >= 0) {
            const std::string& n = s.players[static_cast<std::size_t>(row)].name;
            if (what == FilesState::Missing) return n + " does not have the files of this " + (t.mode == LobbyMode::CoopCampaign ? "mission" : "map");
            return "checking " + n + "'s files";
        }
    }
    for (std::size_t i = 1; i < s.players.size(); ++i)
        if (s.players[i].human && !s.players[i].ready) return "waiting for " + s.players[i].name + " to be ready";
    if (t.loading()) {
        for (const LobbyPlayer& p : s.players)
            if (p.human && !p.haveSave) return p.name + " does not have this saved game";
        int seats = 0;
        for (const LobbySavedSeat& q : t.saveSeats) seats += q.human;
        if (h > seats) return "more players than the saved game had";
        return {};
    }
    switch (t.mode) {
    case LobbyMode::Versus:
        if (rows > t.maxPlayers) return "too many players for this map";
        break;
    case LobbyMode::CoopSkirmish:
        if (rows == h) return "add a computer player to fight";
        if (1 + rows - h > t.maxPlayers) return "too many computer players for this map";
        break;
    case LobbyMode::CoopCampaign:
        if (t.mission.empty() || t.missionSide < 0) return "choose a mission";
        break;
    }
    if (t.mode != LobbyMode::CoopSkirmish) {  // two rows on one start position cannot both spawn there
        for (std::size_t i = 0; i < s.players.size(); ++i)
            for (std::size_t j = i + 1; j < s.players.size(); ++j)
                if (s.players[i].spawn >= 0 && s.players[i].spawn == s.players[j].spawn && t.mode == LobbyMode::Versus)
                    return "two players have the same start position";
    }
    return {};
}

// --- host ----------------------------------------------------------------------------------

LobbyHost::LobbyHost(Transport& t, LobbySettings set, LobbyPlayer host, std::uint64_t rulesHash)
    : t_(t), rulesHash_(rulesHash) {
    state_.set = std::move(set);
    host.human = true;
    host.ready = true;
    host.peer = -1;
    state_.players.push_back(std::move(host));
    state_.players[0].color = state_.players[0].color & 7;
    clients_.resize(1);
    log_.push_back("Hosting");
}

int LobbyHost::rowOfPeer(int peer) const {
    for (int i = 1; i < static_cast<int>(state_.players.size()); ++i)
        if (state_.players[static_cast<std::size_t>(i)].human && state_.players[static_cast<std::size_t>(i)].peer == peer) return i;
    return -1;
}

void LobbyHost::setContentResolver(ContentResolver r) {
    resolver_ = std::move(r);
    contentKey_.clear();
    refreshContent();
}

// The host's fingerprint for the current choice (recomputed only when the choice changed) and every human row's verdict.
void LobbyHost::refreshContent() {
    LobbySettings& t = state_.set;
    if (resolver_) {
        const std::string key = std::to_string(static_cast<int>(t.mode)) + "|" + t.map + "|" + t.mission + "|" + t.campaignId + "|" + std::to_string(t.saveHash);
        if (key != contentKey_) {
            contentKey_ = key;
            t.contentHash = t.loading() ? 0 : resolver_(t);
        }
    }
    for (std::size_t i = 0; i < state_.players.size(); ++i) {
        LobbyPlayer& p = state_.players[i];
        if (!p.human) continue;
        if (i == 0 || t.contentHash == 0) p.files = FilesState::Same;
        else if (p.contentFor != t.contentHash) p.files = FilesState::Unknown;
        else if (p.content == 0) p.files = FilesState::Missing;
        else p.files = p.content == t.contentHash ? FilesState::Same : FilesState::Different;
    }
}

void LobbyHost::changed(bool resetReady) {
    refreshContent();
    if (resetReady)
        for (std::size_t i = 1; i < state_.players.size(); ++i) state_.players[i].ready = false;
    state_.players[0].ready = true;
    ++state_.version;
    if (resetReady) readyResetAt_ = state_.version;
    dirty_ = true;
}

bool LobbyHost::addComputer() {
    if (started_ || state_.set.mode == LobbyMode::CoopCampaign || static_cast<int>(state_.players.size()) >= kLobbyMaxRows) return false;
    const int computers = static_cast<int>(state_.players.size()) - humans(state_);
    const int sidesUsed = (state_.set.mode == LobbyMode::CoopSkirmish ? 1 : humans(state_)) + computers;
    if (sidesUsed >= state_.set.maxPlayers) return false;
    LobbyPlayer p;
    p.human = false;
    p.name = "Computer " + std::to_string(computers + 1);
    p.ready = true;
    state_.players.push_back(p);
    clients_.emplace_back();
    changed(false);
    return true;
}

void LobbyHost::removeRow(int row) {
    if (row <= 0 || row >= static_cast<int>(state_.players.size()) || started_) return;
    const LobbyPlayer p = state_.players[static_cast<std::size_t>(row)];
    if (p.human && p.peer >= 0) {
        const auto r = encodeReject("the host removed you from the game");
        for (int i = 0; i < 3; ++i) t_.send(p.peer, r);
        kicked_.push_back(p.peer);
        log_.push_back(p.name + " was removed");
    }
    state_.players.erase(state_.players.begin() + row);
    clients_.erase(clients_.begin() + row);
    changed(false);
}

void LobbyHost::say(const std::string& text) {
    if (text.empty()) return;
    state_.chat.push_back({state_.players[0].name, clip(text, 160)});
    while (state_.chat.size() > kLobbyChatLines) state_.chat.erase(state_.chat.begin());
    changed(false);
}

void LobbyHost::send(int row) {
    Client& c = clients_[static_cast<std::size_t>(row)];
    const int peer = state_.players[static_cast<std::size_t>(row)].peer;
    if (peer < 0) return;
    const auto d = encodeLobbyState(state_, row, c.chatGot);
    t_.send(peer, d);
}

void LobbyHost::poll(std::uint64_t now) {
    int peer = -1;
    std::vector<std::uint8_t> d;
    while (t_.receive(peer, d)) {
        const auto type = messageType(d);
        if (!type) continue;
        try {
            if (*type == MsgType::Query) {
                if (!started_) {
                    const auto b = beacon(0);
                    t_.send(peer, b);
                }
                continue;
            }
            int row = rowOfPeer(peer);
            if (isTransferMessage(*type)) {
                if (row >= 0 && !started_ && xfer_) {
                    clients_[static_cast<std::size_t>(row)].lastHeard = now;
                    xfer_(peer, *type, d);
                }
                continue;
            }
            if (*type == MsgType::Hello) {
                const HelloMsg h = decodeHello(d);
                if (row < 0) {
                    std::string why;
                    if (h.protocol != kNetProtocol)
                        why = "version mismatch: the host runs network protocol " + std::to_string(kNetProtocol) + ", you run " +
                              std::to_string(h.protocol) + " (use the same OpenD2K build)";
                    else if (h.rulesHash != rulesHash_) {
                        char b[96];
                        std::snprintf(b, sizeof b, " (host %016llx, you %016llx)", static_cast<unsigned long long>(rulesHash_),
                                      static_cast<unsigned long long>(h.rulesHash));
                        why = std::string("game data mismatch: the rules files (data/bin: Templates.bin, VARS.BIN, ...) differ") + b;
                    } else if (started_)
                        why = "the game has already started";
                    else if (std::find(kicked_.begin(), kicked_.end(), peer) != kicked_.end())
                        why = "the host removed you from the game";
                    else if (static_cast<int>(state_.players.size()) >= kLobbyMaxRows ||
                             (state_.set.mode == LobbyMode::Versus && static_cast<int>(state_.players.size()) >= state_.set.maxPlayers) ||
                             (state_.set.mode == LobbyMode::CoopCampaign && humans(state_) >= 4))
                        why = "the game is full";
                    if (!why.empty()) {
                        const auto r = encodeReject(why);
                        t_.send(peer, r);
                        log_.push_back("Refused " + t_.peerName(peer) + ": " + why);
                        continue;
                    }
                    LobbyPlayer p;
                    p.human = true;
                    p.name = h.name.empty() ? "Player " + std::to_string(humans(state_) + 1) : clip(h.name, 32);
                    p.peer = peer;
                    p.house = state_.set.mode == LobbyMode::CoopCampaign ? game::coopDefaultHouse(state_.set.missionHouse) : humans(state_) % 3;
                    // Humans before the computer players (MpStart order); the row goes after the last human.
                    int at = 0;
                    for (int i = 0; i < static_cast<int>(state_.players.size()); ++i)
                        if (state_.players[static_cast<std::size_t>(i)].human) at = i + 1;
                    state_.players.insert(state_.players.begin() + at, p);
                    clients_.insert(clients_.begin() + at, Client{});
                    state_.players[static_cast<std::size_t>(at)].color = firstFreeColour(state_, at);
                    row = at;
                    clients_[static_cast<std::size_t>(row)].peer = peer;
                    clients_[static_cast<std::size_t>(row)].lastHeard = now;
                    log_.push_back(p.name + " joined from " + t_.peerName(peer));
                    changed(false);
                }
                if (started_) {
                    if (!clients_[static_cast<std::size_t>(row)].startMsg.empty()) t_.send(peer, clients_[static_cast<std::size_t>(row)].startMsg);
                } else {
                    clients_[static_cast<std::size_t>(row)].lastHeard = now;
                    send(row);
                }
                continue;
            }
            if (row < 0) continue;
            Client& c = clients_[static_cast<std::size_t>(row)];
            c.lastHeard = now;
            if (*type == MsgType::LobbyClient) {
                if (started_) {
                    if (!c.startMsg.empty()) t_.send(peer, c.startMsg);
                    continue;
                }
                const LobbyClientMsg m = decodeLobbyClient(d);
                LobbyPlayer& p = state_.players[static_cast<std::size_t>(row)];
                LobbyPlayer before = p;
                if (!m.row.name.empty()) p.name = m.row.name;
                p.house = m.row.house;
                if (m.row.customRgb) {
                    if (colourVerdict(state_, row, m.row.customRgb).ok()) {
                        p.customRgb = m.row.customRgb;
                        p.color = formats::nearestPreset(p.customRgb);
                    }
                } else if (colourFree(state_, row, m.row.color)) {
                    p.color = m.row.color;
                    p.customRgb = 0;
                }
                p.team = m.row.team;
                bool spawnFree = true;
                for (std::size_t i = 0; i < state_.players.size(); ++i)
                    if (static_cast<int>(i) != row && m.row.spawn >= 0 && state_.players[i].spawn == m.row.spawn) spawnFree = false;
                if (spawnFree && m.row.spawn < state_.set.maxPlayers) p.spawn = m.row.spawn;
                p.ready = m.row.ready && m.seenVersion >= readyResetAt_;
                p.seat = m.row.seat;
                p.haveSave = m.row.haveSave;
                p.briefDone = state_.briefPhase && m.row.briefDone;
                p.movieDone = state_.moviePhase && m.row.movieDone;
                p.content = m.row.content;
                p.contentFor = m.row.contentFor;
                p.xfer = m.row.xfer;
                p.xferPct = m.row.xferPct;
                refreshContent();
                // Coalesce xferPct-only progress updates into the periodic kStateEveryMs broadcast
                // instead of flooding full LobbyState packets to every client on every 1% step.
                bool any = p.xfer != before.xfer || p.files != before.files || p.content != before.content || p.contentFor != before.contentFor || p.name != before.name || p.house != before.house || p.color != before.color || p.customRgb != before.customRgb || p.team != before.team ||
                           p.spawn != before.spawn || p.ready != before.ready || p.seat != before.seat || p.haveSave != before.haveSave || p.briefDone != before.briefDone || p.movieDone != before.movieDone;
                for (std::size_t i = 0; i < m.chat.size(); ++i) {
                    const std::uint32_t idx = m.chatBase + static_cast<std::uint32_t>(i);
                    if (idx != c.chatGot) continue;  // known, or a gap (comes again)
                    ++c.chatGot;
                    state_.chat.push_back({p.name, m.chat[i]});
                    while (state_.chat.size() > kLobbyChatLines) state_.chat.erase(state_.chat.begin());
                    any = true;
                }
                if (any) changed(false);
                else if (now - c.lastSent > 150) {  // (acks: answer soon, but not to every datagram)
                    send(row);
                    c.lastSent = now;
                }
            } else if (*type == MsgType::Abort && !started_) {
                log_.push_back(state_.players[static_cast<std::size_t>(row)].name + " left");
                state_.players.erase(state_.players.begin() + row);
                clients_.erase(clients_.begin() + row);
                changed(false);
            }
        } catch (const SaveError&) {
            // malformed: ignore
        }
    }
    if (started_) return;
    // Silent clients leave.
    for (int i = static_cast<int>(state_.players.size()) - 1; i >= 1; --i) {
        const LobbyPlayer& p = state_.players[static_cast<std::size_t>(i)];
        if (!p.human || p.peer < 0) continue;
        if (now - clients_[static_cast<std::size_t>(i)].lastHeard > kHostDropMs) {
            log_.push_back(p.name + " left (connection lost)");
            state_.players.erase(state_.players.begin() + i);
            clients_.erase(clients_.begin() + i);
            changed(false);
        }
    }
    for (int i = 1; i < static_cast<int>(state_.players.size()); ++i) {
        Client& c = clients_[static_cast<std::size_t>(i)];
        if (state_.players[static_cast<std::size_t>(i)].peer < 0) continue;
        if (dirty_ || now - c.lastSent >= kStateEveryMs) {
            send(i);
            c.lastSent = now;
        }
    }
    dirty_ = false;
    if (autoStart > 0 && humans(state_) >= autoStart && lobbyBlocker(state_).empty()) start(autoSeed, autoDataHash);
}

bool LobbyHost::beginBriefing() {
    if (started_ || !lobbyBlocker(state_).empty() || state_.set.mode != LobbyMode::CoopCampaign || !state_.set.briefing) return false;
    state_.briefPhase = true;
    for (LobbyPlayer& p : state_.players) p.briefDone = false;
    changed(false);
    return true;
}

void LobbyHost::hostBriefed() {
    if (!state_.briefPhase || state_.players.empty() || state_.players[0].briefDone) return;
    state_.players[0].briefDone = true;
    changed(false);
}

void LobbyHost::cancelBriefing() {
    if (!state_.briefPhase) return;
    state_.briefPhase = false;
    for (LobbyPlayer& p : state_.players) p.briefDone = false;
    changed(false);
}

bool LobbyHost::beginMovies() {
    if (started_ || !lobbyBlocker(state_).empty() || state_.set.mode != LobbyMode::CoopCampaign ||
        state_.set.cutscenes != game::CoopCutscenes::Together)
        return false;
    state_.briefPhase = false;
    state_.moviePhase = true;
    for (LobbyPlayer& p : state_.players) p.briefDone = p.movieDone = false;
    changed(false);
    return true;
}

void LobbyHost::hostMovieDone() {
    if (!state_.moviePhase || state_.players.empty() || state_.players[0].movieDone) return;
    state_.players[0].movieDone = true;
    changed(false);
}

void LobbyHost::cancelMovies() {
    if (!state_.moviePhase) return;
    state_.moviePhase = false;
    for (LobbyPlayer& p : state_.players) p.movieDone = false;
    changed(false);
}

bool LobbyHost::start(std::uint32_t seed, std::uint64_t dataHash) {
    if (started_ || !lobbyBlocker(state_).empty()) return false;
    // Co-op: nobody starts the mission while a partner is still in the briefing or the intro movie (a skip only
    // ends the skipper's own movie). A leaver counts as done; Cancel returns everybody to the lobby.
    if ((state_.moviePhase && !moviesComplete(state_)) || (state_.briefPhase && !briefingComplete(state_))) return false;
    start_ = startFromLobby(state_, seed);
    start_.dataHash = dataHash;
    started_ = true;
    // Who plays which MpStart player: the humans in row order (a saved game: the rows' seats).
    const std::vector<int> seats = lobbySeats(state_);
    int k = 0;
    for (int i = 0; i < static_cast<int>(state_.players.size()); ++i) {
        if (!state_.players[static_cast<std::size_t>(i)].human) continue;
        clients_[static_cast<std::size_t>(i)].player = state_.set.loading() ? seats[static_cast<std::size_t>(i)] : k;
        ++k;
    }
    // The mesh table: the address of every player's machine as the host knows it.
    std::vector<std::string> mesh(start_.players.size());
    for (int i = 0; i < static_cast<int>(state_.players.size()); ++i) {
        const LobbyPlayer& p = state_.players[static_cast<std::size_t>(i)];
        const int pl = clients_[static_cast<std::size_t>(i)].player;
        if (!p.human || pl < 0 || pl >= static_cast<int>(mesh.size())) continue;
        mesh[static_cast<std::size_t>(pl)] = i == 0 ? std::string(kMeshHost) : t_.meshAddress(p.peer);
    }
    for (int i = 1; i < static_cast<int>(state_.players.size()); ++i) {
        const LobbyPlayer& p = state_.players[static_cast<std::size_t>(i)];
        Client& c = clients_[static_cast<std::size_t>(i)];
        if (!p.human || c.player < 0) continue;
        c.startMsg = encodeStartMsg(c.player, start_, mesh);
        t_.send(p.peer, c.startMsg);
    }
    log_.push_back("Starting");
    return true;
}

NetConfig LobbyHost::config() const {
    NetConfig c;
    c.start = start_;
    c.localPlayer = std::max(0, clients_[0].player);
    c.host = true;
    for (int i = 1; i < static_cast<int>(state_.players.size()); ++i) {
        const LobbyPlayer& p = state_.players[static_cast<std::size_t>(i)];
        const Client& cl = clients_[static_cast<std::size_t>(i)];
        if (p.human && cl.player >= 0 && cl.player != c.localPlayer) c.links.push_back({p.peer, cl.player, cl.startMsg});
    }
    return c;
}

void LobbyHost::close() {
    if (started_) return;
    const auto r = encodeReject("the host closed the game");
    for (const LobbyPlayer& p : state_.players)
        if (p.human && p.peer >= 0)
            for (int i = 0; i < 3; ++i) t_.send(p.peer, r);
}

std::vector<std::uint8_t> LobbyHost::beacon(std::uint16_t port) const {
    LanGame g;
    g.protocol = kNetProtocol;
    g.port = port;
    g.host = state_.players[0].name;
    g.mode = state_.set.mode;
    g.title = g.mode == LobbyMode::CoopCampaign ? state_.set.missionTitle : state_.set.mapTitle;
    if (g.title.empty()) g.title = g.mode == LobbyMode::CoopCampaign ? state_.set.mission : state_.set.map;
    g.players = humans(state_);
    g.maxPlayers = g.mode == LobbyMode::CoopCampaign ? 4 : state_.set.maxPlayers;
    return encodeBeacon(g);
}

// --- client --------------------------------------------------------------------------------

LobbyClient::LobbyClient(Transport& t, int hostPeer, std::string name, std::uint64_t rulesHash, std::uint64_t nowMs,
                         std::uint32_t timeoutMs)
    : t_(t), host_(hostPeer), rulesHash_(rulesHash), begin_(nowMs), timeout_(timeoutMs) {
    mine_.name = clip(std::move(name), 32);
}

void LobbyClient::say(const std::string& text) {
    if (text.empty()) return;
    chat_.push_back(clip(text, 160));
    dirty_ = true;
}

void LobbyClient::poll(std::uint64_t now) {
    if (state_ == State::Started || state_ == State::Rejected || state_ == State::TimedOut) return;
    int peer = -1;
    std::vector<std::uint8_t> d;
    while (t_.receive(peer, d)) {
        if (peer != host_) continue;
        const auto type = messageType(d);
        if (!type) continue;
        if (isTransferMessage(*type)) {
            if (xfer_ && state_ == State::InLobby) xfer_(*type, d);
            continue;
        }
        try {
            if (*type == MsgType::LobbyState) {
                LobbyStateMsg m = decodeLobbyState(d);
                lastHeard_ = now;
                if (m.state.version < lobby_.version && state_ == State::InLobby) continue;  // an older one, late
                lobby_ = std::move(m.state);
                you_ = m.you;
                chatAck_ = std::max(chatAck_, std::min<std::uint32_t>(m.chatAck, static_cast<std::uint32_t>(chat_.size())));
                state_ = State::InLobby;
                if (you_ >= 0) {
                    const LobbyPlayer& row = lobby_.players[static_cast<std::size_t>(you_)];
                    if (!mineInit_) {
                        const std::string name = mine_.name;
                        mine_ = row;
                        if (!name.empty()) mine_.name = name;
                        mineInit_ = true;
                        if (autoReady) mine_.ready = true;
                        dirty_ = true;
                    } else if (!dirty_ && now >= pendingUntil_) {
                        // The host's word (a refused colour / start position, ready reset by a rule change),
                        // unless a local change is on its way.
                        mine_.color = row.color;
                        mine_.customRgb = row.customRgb;
                        mine_.spawn = row.spawn;
                        mine_.ready = autoReady || row.ready;
                    }
                    if (content_) {
                        // The host's choice changed: fingerprint it here (0 = this machine cannot load it) and tell the host.
                        const std::string key = contentKey(lobby_.set);
                        if (key != contentKey_ && mineInit_) {
                            contentKey_ = key;
                            if (lobby_.set.contentHash != 0) {
                                mine_.content = content_(lobby_.set);
                                mine_.contentFor = lobby_.set.contentHash;
                                dirty_ = true;
                            }
                        }
                    }
                    if (!lobby_.moviePhase) mine_.movieDone = false;
                    else if (row.movieDone) mine_.movieDone = true;
                    if (!lobby_.briefPhase) {
                        mine_.briefDone = false;  // (no briefing running: the next one starts unread)
                    } else if (row.briefDone) {
                        mine_.briefDone = true;
                    }
                }
            } else if (*type == MsgType::Reject) {
                error_ = decodeReject(d);
                state_ = State::Rejected;
                return;
            } else if (*type == MsgType::Start) {
                const StartMsg s = decodeStartMsg(d);
                start_ = s.start;
                player_ = s.player;
                mesh_ = s.mesh;
                state_ = State::Started;
                return;
            }
        } catch (const SaveError& e) {
            if (*type == MsgType::Start || *type == MsgType::LobbyState) {
                error_ = std::string("cannot read the host's game (") + e.what() + "): use the same OpenD2K build";
                state_ = State::Rejected;
                return;
            }
        }
    }
    if (state_ == State::Connecting && now - begin_ > timeout_) {
        error_ = "no answer from the host (check the address, that the host is waiting, and its firewall / UDP port)";
        state_ = State::TimedOut;
        return;
    }
    if (state_ == State::InLobby && now - lastHeard_ > kClientLostMs) {
        error_ = "lost the connection to the host";
        state_ = State::TimedOut;
        return;
    }
    if (state_ == State::Connecting) {
        if (lastSent_ == 0 || now - lastSent_ >= 250) {
            const auto h = encodeHello({kNetProtocol, rulesHash_, mine_.name});
            t_.send(host_, h);
            lastSent_ = now;
        }
        return;
    }
    if (dirty_ || now - lastSent_ >= kClientEveryMs) {
        if (dirty_) pendingUntil_ = now + kPendingMs;
        LobbyClientMsg m;
        m.row = mine_;
        m.seenVersion = lobby_.version;
        m.chatBase = chatAck_;
        for (std::size_t i = chatAck_; i < chat_.size() && m.chat.size() < 8; ++i) m.chat.push_back(chat_[i]);
        const auto b = encodeLobbyClient(m);
        t_.send(host_, b);
        lastSent_ = now;
        dirty_ = false;
    }
}

void LobbyClient::leave() {
    if (state_ == State::Started) return;
    const auto a = encodeAbort(std::max(0, you_), "left the lobby");
    for (int i = 0; i < 3; ++i) t_.send(host_, a);
}

NetConfig LobbyClient::config() const {
    NetConfig c;
    c.start = start_;
    c.localPlayer = player_;
    c.host = false;
    if (mesh_.empty()) {  // (no mesh table: a star around the host, player 0)
        c.links.push_back({host_, 0, {}});
        return c;
    }
    // A mesh: a link to every other human player's machine (the host's is the lobby's peer).
    for (int p = 0; p < static_cast<int>(mesh_.size()); ++p) {
        if (p == player_ || mesh_[static_cast<std::size_t>(p)].empty()) continue;
        int peer = -1;
        if (mesh_[static_cast<std::size_t>(p)] == kMeshHost) peer = host_;
        else if (resolve_) peer = resolve_(mesh_[static_cast<std::size_t>(p)]);
        if (peer >= 0) c.links.push_back({peer, p, {}});
    }
    return c;
}

void LobbyClient::abort(const std::string& reason) {
    const auto a = encodeAbort(player_, reason);
    for (int i = 0; i < 5; ++i) t_.send(host_, a);
}

}  // namespace d2k::net
