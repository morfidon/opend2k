#pragma once
// Networked multiplayer on the platform side (docs/multiplayer.md Phases B + C): the lobby connection
// (host / join, LAN discovery), the data fingerprint, the start conversion, the World factory of a
// multiplayer start (skirmish or co-op mission), the headless runner, and the NetGame a Session plays
// through. The lockstep and the lobby protocol are src/net (no SDL).

#include "formats/content_manifest.hpp"
#include "game/lockstep.hpp"
#include "net/discovery.hpp"
#include "net/file_transfer.hpp"
#include "net/internet_transport.hpp"
#include "net/online_regions.hpp"
#include "net/lobby.hpp"
#include "net/net_session.hpp"
#include "net/udp.hpp"
#include "platform/game_data.hpp"
#include "platform/options.hpp"
#include "platform/settings.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace d2k::platform {

// A message the network layer (src/net, English only, no UI text) produced, in the UI language: the exact
// text or one of its known patterns ("... (%s)") through the multiplayer rows of render/ui_text; unknown text stays.
std::string trNet(const std::string& english);
// A region's shown name (America / Europe / Asia translated; an id or an address stays).
std::string trRegion(const net::OnlineRegion& r);

// The rules files every peer must share (data/bin: Templates.bin, VARS.BIN, SPEED, ARMOUR, TILEDATA,
// TECHPOS, BUILEXP, CIRCLES, TILEATR1..7): FNV-1a of names + bytes; checked at HELLO.
std::uint64_t mpRulesHash(const std::string& dataDir);
bool mpCanStartWithLocalContent(const std::string& dataDir, const game::MpStart& m);
// The content fingerprint of a lobby choice (formats/content_manifest.hpp): the map / mission and everything it loads.
// 0 = this machine cannot load it (a file is missing) or nothing to check (a saved game).
std::uint64_t mpContentHash(const std::string& dataDir, const net::LobbySettings& set);
// The files behind it (the file transfer's offer; `overlay`: a download folder, platform/mp_downloads.hpp).
formats::ContentManifest mpContent(const std::string& dataDir, bool mission, const std::string& file, const std::string& campaignId,
                                   const std::string& overlay = {});
// MpStart::dataHash: the fingerprint of that multiplayer map (the same value mpContentHash gives the lobby).
std::uint64_t mpDataHash(const std::string& dataDir, const std::string& map);
// The same for any start: a co-op mission also covers its .ini and its mods folder.
std::uint64_t mpDataHash(const std::string& dataDir, const game::MpStart& m);
// "modern,unlimited-units,rally,queue,attack-move,unlimited-orders,pause" -> mp_rules bits.
std::uint32_t parseMpRules(const std::string& list);
// What App::startGame / loadGameData need to build that game.
GameStart gameStartOf(const game::MpStart& m);
// The World of a multiplayer start: the skirmish constructor, or a co-op mission (the campaign
// constructor as the mission's player + game::applyMpCampaign). Every peer builds it the same way.
std::unique_ptr<game::World> makeMpWorld(const GameData& g, const game::MpStart& m);

// A campaign mission as a co-op game: the mission's player side, an allied side a second player can take
// (sides with at least two units, allied both ways; -1 none) and the co-op modes it offers with the reasons
// (game::analyseCoopMission on the mission's World at tick 0, plus the override table). ok = false: not playable.
struct CoopMissionInfo {
    bool ok = false;
    int missionSide = -1, missionHouse = 0, allySide = -1, allyHouse = 0;
    game::CoopPlan plan;
    std::string error;
};
CoopMissionInfo coopMissionInfo(const std::string& dataDir, const std::string& map);
// The co-op table of every campaign mission (A/H/O 1-9 with their variants from Missions/*.ini, plus the
// built-in campaigns' missions): coopPlanIni sections in a fixed order (assets/coop/missions.ini).
// `reviewDir` non-empty: also an overview image per mission (terrain, objects, the spawn and its window).
std::string coopTable(const std::string& dataDir, const std::string& reviewDir = {});
// Fills the lobby's co-op fields from an analysed mission (availability, reasons, spawn, the default mode).
void coopInto(net::LobbySettings& set, const CoopMissionInfo& ci);

// The lobby defaults of a command-line host (--host [--mp-mode] [--mp-mission] [--mp-rules] ...): the
// host's skirmish settings, or the default values for headless runs.
net::LobbySettings lobbySettingsFrom(const Options& o, const Settings& s, const std::string& dataDir);

// A networked game in progress: the socket and the lockstep session. Destroying it while the game
// runs leaves the game properly (the others are told; up to 2 s).
struct NetGame {
    std::unique_ptr<net::Transport> transport;  // UdpTransport (LAN / direct IP) or InternetTransport
    net::InternetTransport* online = nullptr;    // the transport when it is an internet game
    std::unique_ptr<net::NetSession> session;
    std::string reportDir;  // where a desync report goes (the user data folder)
    void sampleFrame(std::uint32_t tick, std::uint64_t totalWaitNs);
    void measuredStep(game::World& world);
    ~NetGame();
private:
    struct PerfWindow {
        std::uint32_t firstTick = 0, lastTick = 0, worstTick = 0;
        double seconds = 0, maxFrameMs = 0, simulationMs = 0, syncMs = 0, waitMs = 0;
        double worstSimulationMs = 0, worstSyncMs = 0, worstWaitMs = 0;
        std::string path;
    };
    void writePerformance();
    std::vector<PerfWindow> windows_;
    std::uint64_t firstFrame_ = 0, lastFrame_ = 0, previousWait_ = 0;
    double frameSimulationMs_ = 0, frameSyncMs_ = 0;
};

// The connection before the game: a hosted lobby (with its LAN beacon) or a joined one.
class NetConnect {
public:
    static std::unique_ptr<NetConnect> host(const net::LobbySettings& set, const net::LobbyPlayer& me, std::uint16_t port,
                                            std::uint64_t rulesHash, std::string& error);
    static std::unique_ptr<NetConnect> join(const std::string& address, const std::string& name, std::uint64_t rulesHash,
                                            std::uint64_t nowMs, std::string& error);
    // Internet play (docs/online-play.md) through the online server `server` ("host[:port]"): a hosted
    // room (public or private, optional password) or a room joined by its code / invite link.
    struct OnlineHost {
        std::string server, roomName, password;  // server: the chosen region's
        bool isPublic = true;
        bool relayOnly = false;                  // "Connection: Always use server relay"
        std::vector<net::OnlineRegion> regions;  // for the invite link (no ?server= for a listed region)
    };
    static std::unique_ptr<NetConnect> hostOnline(const net::LobbySettings& set, const net::LobbyPlayer& me, const OnlineHost& online,
                                                  std::uint64_t rulesHash, std::string& error);
    // `server` + `code`: from net::resolveRoom (the region in the code picks the server).
    static std::unique_ptr<NetConnect> joinOnline(const std::string& server, const std::string& code, const std::string& password,
                                                  const std::string& name, std::uint64_t rulesHash, std::uint64_t nowMs, std::string& error,
                                                  bool relayOnly = false);
    net::InternetTransport* online() const { return online_; }  // null for LAN / direct IP
    std::string inviteLink() const;                              // online host: the room's link ("" before the code)
    ~NetConnect();
    void poll(std::uint64_t nowMs);
    bool isHost() const { return host_ != nullptr; }
    bool started() const;
    bool failed() const { return !error_.empty(); }
    const std::string& error() const { return error_; }
    std::vector<std::string> statusLines() const;  // the command line's waiting screen
    const game::MpStart& start() const;
    // After started(): the game (moves the socket into it).
    std::unique_ptr<NetGame> takeGame(std::uint64_t nowMs);
    // Joiner: the game cannot start here (data mismatch): tell the host.
    void abort(const std::string& reason);
    // The content fingerprints of the lobby (docs/multiplayer.md "Same files on every machine"): host and joiner
    // fingerprint the chosen map / mission in `dataDir`. Call once after creating the connection.
    void attachContent(const std::string& dataDir);
    // The lobby.
    net::LobbyHost* lobbyHost() { return host_.get(); }
    net::LobbyClient* lobbyClient() { return join_.get(); }
    const net::LobbyState& lobby() const;
    int myRow() const;
    bool inLobby() const;  // host: always; client: the host answered
    std::uint16_t port() const { return port_; }
    const std::string& address() const { return address_; }
    // Host: start the game now (the seed from the clock unless given).
    bool hostStart(const std::string& dataDir, std::uint32_t seed = 0);
    // Host: resume a multiplayer save (saves/mp/*.d2kmp) - the lobby shows its players and rules, the rows take
    // its seats; "" goes back to a new game with the lobby's settings from before. False + `error`: unreadable.
    bool hostLoad(const std::string& path, std::string& error);
    // The save being loaded on this machine ("" = a new game, or a joiner without the host's save).
    const std::string& savePath() const { return savePath_; }
    // Leaving the lobby (host: closes it for everyone).
    void leave();

    // The in-lobby transfer of community content (docs/multiplayer.md section 14). Joiner: this machine's transfer.
    struct Transfer {
        net::XferState state = net::XferState::None;
        float progress = 0;           // 0..1
        std::uint64_t done = 0, total = 0;  // bytes received / wanted
        std::string error;            // Failed / MissingOriginal: why (English, net layer)
    };
    Transfer transfer() const;
    // Joiner: the host can send its choice's files and this machine's differ (and nothing is running).
    bool canRequestFiles() const;
    void requestFiles(std::uint64_t nowMs);  // "Get files from host"
    // Host: the transfers running to joiners (for the log / tests).
    int activeSenders() const;
    // Screenshots (--menu-page lobby-transfer): show this state instead of the real one.
    void setFakeTransfer(const Transfer& t) { fake_ = t; }

private:
    void pollTransfers(std::uint64_t nowMs);
    void onHostTransfer(int peer, net::MsgType type, std::span<const std::uint8_t> d);
    void onJoinTransfer(net::MsgType type, std::span<const std::uint8_t> d);
    std::string dataDir_;
    std::uint64_t pollNow_ = 0;
    // host
    std::uint64_t offerFp_ = 0;
    formats::TransferManifest offer_;
    std::vector<std::unique_ptr<net::FileSender>> senders_;
    // joiner
    std::unique_ptr<net::FileReceiver> receiver_;
    net::LobbySettings receiverSet_;
    std::uint64_t failedFp_ = 0, rowSentAt_ = 0;
    bool receiverSeen_ = false;  // its end was handled
    Transfer last_;
    std::optional<Transfer> fake_;

    void pollOnline();  // net_online.cpp
    std::unique_ptr<net::Transport> t_;
    net::InternetTransport* online_ = nullptr;
    std::vector<net::OnlineRegion> regions_;
    std::unique_ptr<net::LobbyHost> host_;
    std::unique_ptr<net::LobbyClient> join_;
    std::unique_ptr<net::LanBeacon> beacon_;
    std::string address_, error_;
    std::uint16_t port_ = 0;
    bool left_ = false;
    std::string savePath_;
    std::uint64_t checkedSave_ = 0;            // joiner: the save hash looked for last
    std::optional<net::LobbySettings> beforeLoad_;  // host: the lobby settings before a save was picked
};

// Internet play (net_online.cpp): the waiting-screen lines of an online connection (room code, link, path).
void onlineStatusLines(const net::InternetTransport& t, const std::string& inviteLink, std::vector<std::string>& out);
// The connections of an online game, one per peer: "direct 34 ms" / "relayed 120 ms" / "connecting".
std::string onlinePeerLink(const net::InternetTransport& t, int peer);
// The online regions: --server, else the saved setting, else net::defaultRegions().
// The map (co-op campaign: mission) title an online room shows and the server's stats count.
std::string onlineRoomMap(const net::LobbySettings& set);
std::vector<net::OnlineRegion> onlineRegionsOf(const Options& o, const Settings& s);
std::vector<net::OnlineRegion> onlineRegionsOf(const Settings& s);
// The command line's connection: an online room (--server / --room / --join-room / an invite link) or
// LAN / direct IP (--host [--port] / --join HOST[:PORT]).
std::unique_ptr<NetConnect> hostFromOptions(const Options& o, const Settings& s, const net::LobbySettings& set, const net::LobbyPlayer& me,
                                            std::uint64_t rulesHash, std::string& error);
std::unique_ptr<NetConnect> joinFromOptions(const Options& o, const Settings& s, const std::string& name, std::uint64_t rulesHash,
                                            std::uint64_t nowMs, std::string& error);

// `d2k --host/--join ... --mp-headless`: connect, play --ticks N with scripted orders, print
// "MP-RESULT ..." with the final sync hash. 0 = finished in sync, 2 = desync, 1 = error.
int runMpHeadless(const Options& o, const Settings& s, const std::string& dataDir, const std::string& reportDir);

}  // namespace d2k::platform
