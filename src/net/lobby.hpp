#pragma once
// The multiplayer lobby (docs/multiplayer.md "Phase C"): the host owns the lobby state (players,
// computer players, rules, chat) and sends all of it to every client whenever it changes and every
// 500 ms; a client sends its own row (name, house, colour, team, start, ready) and its chat lines
// not yet acknowledged, every 300 ms and on change. Both directions are idempotent full states, so
// a lost datagram never matters. When everyone is ready the host turns the lobby into the
// game::MpStart (startFromLobby) and sends START; the lockstep (NetSession) takes over from there.
// Also the LAN discovery datagrams (QUERY / BEACON; the sockets are net/discovery.hpp).
// Pure: a Transport and the caller's clock, no SDL, no sockets.

#include "formats/colour_ramp.hpp"
#include "game/lockstep.hpp"
#include "net/net_session.hpp"
#include "net/protocol.hpp"
#include "net/transport.hpp"

#include <array>
#include <functional>
#include <optional>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace d2k::net {

// Versus: every human a side. CoopSkirmish: every human on side 0 (shared command) against the
// computer players. CoopCampaign: a campaign mission in one of the co-op modes (game/coop.hpp): the
// humans share the mission's player side, or the second human plays the mission's allied side, or the
// second human gets an own base on a free side slot.
enum class LobbyMode : std::uint8_t { Versus = 0, CoopSkirmish = 1, CoopCampaign = 2 };

// Whether a player has the same game files as the host for the chosen map / mission (docs/multiplayer.md
// "Same files on every machine"). Worked out by the host from the fingerprint the player reports.
enum class FilesState : std::uint8_t { Unknown = 0, Same = 1, Missing = 2, Different = 3 };

// A joiner's file transfer from the host (net/file_transfer.hpp), as its row reports it.
enum class XferState : std::uint8_t { None = 0, Running = 1, Done = 2, Failed = 3, MissingOriginal = 4 };
// What the host can send for its choice (LobbySettings::transfer): Nothing = no community file (the original game's
// own content, or not checked), Offer = the community files can be sent, Refused = they cannot (too large, a file type
// that is not allowed, ...).
enum class XferAvail : std::uint8_t { Nothing = 0, Offer = 1, Refused = 2 };

struct LobbyPlayer {
    bool human = true;   // false: a computer player (added by the host)
    std::string name;
    int house = 0;       // 0 Atreides, 1 Harkonnen, 2 Ordos
    int color = 0;       // 0..7 (bin/COLOURS row), unique among the humans (with a free colour: the nearest preset)
    int team = 0;        // 0 none, 1..4 (equal teams are allies)
    int spawn = -1;      // start position (map order), -1 random
    bool ready = false;  // humans; the host is always ready
    int peer = -1;       // host only, not sent: the client's transport peer (-1: the host / a computer)
    // A saved game being loaded (LobbySettings::saveHash): the saved player whose side this row takes (-1 =
    // the first free one), and whether this machine has that save (the host checks every row).
    int seat = -1;
    bool haveSave = false;
    bool movieDone = false;  // humans: finished (or skipped, or cannot play) the shared intro movie (only while LobbyState::moviePhase)
    bool briefDone = false;  // humans: finished the co-op mission briefing (only meaningful while LobbyState::briefPhase)
    // The content fingerprint of the host's choice as this machine computes it (0 = it cannot load it: a file is
    // missing) and the host fingerprint (LobbySettings::contentHash) it was computed for; `files` is the host's verdict
    // (sent to everybody, the start is blocked unless every human is Same).
    std::uint64_t content = 0, contentFor = 0;
    FilesState files = FilesState::Unknown;
    // Its file transfer from the host (reported by the joiner, relayed to everybody) and the percentage done.
    XferState xfer = XferState::None;
    std::uint8_t xferPct = 0;
    std::uint32_t customRgb = 0;  // a free colour (0x00RRGGBB, formats/colour_ramp.hpp); 0 = the preset `color`
};

// A player of the saved game the lobby loads (shown; the host's rows take these seats).
struct LobbySavedSeat {
    std::string name;
    bool human = true;
    int side = 0, house = 0, color = 0;
};

struct LobbySettings {
    LobbyMode mode = LobbyMode::Versus;
    std::string map = "2PLAY1.MAP";  // skirmish map file (MultiplayerMaps.ini)
    std::string mapTitle;            // shown
    int maxPlayers = 2;              // the map's start positions (skirmish); the campaign: 4
    // The host's content fingerprint of the map / mission and everything it loads (formats/content_manifest.hpp),
    // 0 = not checked. Every joiner computes its own (LobbyClient::setContentResolver) and the lobby shows who matches.
    std::uint64_t contentHash = 0;
    // The in-lobby file transfer (docs/multiplayer.md section 14): what the host can send for this choice (worked out
    // by the host with the fingerprint; the bytes it would send) and the host's rule "Send missing files
    // automatically" (on: a joiner whose files are Missing / Different starts the transfer without a click).
    XferAvail transfer = XferAvail::Nothing;
    std::uint64_t transferBytes = 0;
    bool autoSendFiles = true;
    // CoopCampaign: the mission (campaign map file), its title, community campaign id ("" = the
    // original campaign), the mission's player side and an allied side a second human can take
    // (-1: none) with their houses (for display).
    std::string mission, missionTitle, campaignId;
    int missionSide = -1, allySide = -1, missionHouse = 0, allyHouse = 0;
    // The co-op mode the host chose and what the mission offers (game::analyseCoopMission): a bit per
    // game::CoopMode, the game::CoopReason of every unavailable mode (+ its number: the free area found),
    // own base: player 2's side slot and the MCV's cell.
    game::CoopMode coopMode = game::CoopMode::Shared;
    std::uint8_t coopAvail = 1;
    std::array<std::uint8_t, game::kCoopModes> coopReason{};
    int coopReasonArg = 0;
    int partnerSide = -1, spawnX = -1, spawnY = -1;
    bool partnerHouseFree = false;  // host rule "Partner house": false = the mission's player house, true = free choice of Atreides / Harkonnen / Ordos / Emperor / Mercenaries
    std::uint8_t usedColours = 0;  // own base: colours the mission's sides show (game::coopPartnerColour)
    bool coopOffers(game::CoopMode m) const { return (coopAvail >> static_cast<int>(m)) & 1; }
    bool takeAlly() const { return coopMode == game::CoopMode::Ally && allySide >= 0; }
    bool ownBase() const { return coopMode == game::CoopMode::OwnBase && partnerSide >= 0; }
    // The lobby values and rules (docs/multiplayer.md "Lobby rules"; cheats are always off).
    int techLevel = 7;
    std::uint32_t credits = 5000;
    int unitCount = 10;
    int worms = 1;
    int difficulty = 1;  // the computer players' (and a co-op mission's) difficulty 0..2
    bool crates = false;
    game::CoopCutscenes cutscenes = game::CoopCutscenes::Together;  // co-op mission lobby rule "Cutscenes": Off / Each player / Together
    bool briefing = true;  // co-op mission lobby rule "Briefing before the mission": every player sees the briefing first
    std::uint32_t rules = 0;  // game::mp_rules bits
    int gameSpeed = 80;  // Fast for new multiplayer lobbies.
    int inputDelay = 6;
    bool adaptiveDelay = true;  // the input delay follows the round trips (else inputDelay for the whole game)
    int pauses = 3;       // pauses per player (game::kUnlimitedPauses = unlimited)
    bool leaverAi = true; // a leaver's side goes to the computer player (else it stays idle)
    // Pause rules (with the tactical-pause rule; else the shared pause: anyone, no limit on its length, no
    // orders while paused): who may pause, the longest pause (0 = no limit), orders while paused.
    game::PauseWho pauseWho = game::PauseWho::Anyone;
    int pauseMaxSec = 0;
    bool pauseOrders = true;
    std::uint8_t dayNight = 0;  // "Sync day/night": game::kDayNightOff, else the shared cycle's start (MpStart::dayNight)
    // A saved multiplayer game to resume (game::MpSave::contentHash; 0 = a new game): its title, tick and players.
    // The map / mission and every rule come from the save then (shown read-only).
    std::uint64_t saveHash = 0;
    std::string saveTitle;
    std::uint32_t saveTick = 0;
    std::vector<LobbySavedSeat> saveSeats;
    bool loading() const { return saveHash != 0; }
};

struct LobbyChatLine {
    std::string name, text;
};

struct LobbyState {
    std::uint32_t version = 0;  // +1 on every change
    LobbySettings set;
    bool moviePhase = false;           // Cutscenes: Together: the shared intro movie plays for everybody, the game starts when all are done
    bool briefPhase = false;           // the host pressed Start with the briefing rule: everybody is on the briefing screen
    std::vector<LobbyPlayer> players;  // [0] = the host
    std::vector<LobbyChatLine> chat;   // the last kLobbyChatLines lines
    // The host only (never sent): the resume start of the saved game being loaded (set.saveHash).
    std::optional<game::MpStart> loaded;
};
inline constexpr std::size_t kLobbyChatLines = 40;
inline constexpr int kLobbyMaxRows = 8;

std::vector<std::uint8_t> encodeLobbyState(const LobbyState& s, int yourRow, std::uint32_t yourChatAck);
struct LobbyStateMsg {
    LobbyState state;
    int you = -1;               // your row (-1: not in the game)
    std::uint32_t chatAck = 0;  // how many of your chat lines the host has
};
LobbyStateMsg decodeLobbyState(std::span<const std::uint8_t> d);  // throws game::SaveError

struct LobbyClientMsg {
    LobbyPlayer row;                // human, peer ignored
    std::uint32_t seenVersion = 0;  // the lobby version the row was set against (a Ready from before a rule change is void)
    std::uint32_t chatBase = 0;     // index of chat[0] among this client's lines
    std::vector<std::string> chat;  // lines the host has not acknowledged
};
std::vector<std::uint8_t> encodeLobbyClient(const LobbyClientMsg& m);
LobbyClientMsg decodeLobbyClient(std::span<const std::uint8_t> d);

// LAN discovery.
struct LanGame {
    std::string address;  // "192.168.1.20:47100" (filled by the receiver)
    std::uint16_t port = 0;
    std::uint32_t protocol = 0;
    std::string host, title;  // the host's name, the map / mission title
    LobbyMode mode = LobbyMode::Versus;
    int players = 0, maxPlayers = 0;
};
std::vector<std::uint8_t> encodeQuery();
std::vector<std::uint8_t> encodeBeacon(const LanGame& g);
LanGame decodeBeacon(std::span<const std::uint8_t> d);

// The lobby as a game start: the humans in row order (row 0, the host = player 0), then the
// computer players. Co-op modes give the humans their shared sides. Pure.
game::MpStart startFromLobby(const LobbyState& s, std::uint32_t seed);
// A saved game: the MpStart player index (seat) each lobby row takes (-1 for computer rows / no seat left).
// Rows that chose a seat get it, the others the free human seats in order.
std::vector<int> lobbySeats(const LobbyState& s);
// The saved game's players as the lobby shows them (from the resume start).
std::vector<LobbySavedSeat> savedSeatsOf(const game::MpStart& resume);
// Why the host cannot start yet ("" = it can): not everyone ready, too few players, ...
std::string lobbyBlocker(const LobbyState& s);
// First human joiner with missing or unchecked files, or -1 if everyone can proceed.
int firstFilesProblem(const LobbyState& s, FilesState* what = nullptr);
// The identity of what the host chose (mode, map / mission, campaign, fingerprint): a changed key means the players
// must compute their fingerprint again.
std::string contentKey(const LobbySettings& s);
// Computes a fingerprint of the chosen map / mission on this machine (0 = cannot load it here).
using ContentResolver = std::function<std::uint64_t(const LobbySettings&)>;
// The briefing phase: every human is done (the host then starts the game). Names of the humans still reading.
bool briefingComplete(const LobbyState& s);
// The shared intro movie phase (Cutscenes: Together): every human is done (the host then starts the game).
bool moviesComplete(const LobbyState& s);
std::vector<std::string> moviesWaitingFor(const LobbyState& s);
std::vector<std::string> briefingWaitingFor(const LobbyState& s);
// Whether a row may take colour `c` (unique among the humans; co-op partners share the host's).
bool colourFree(const LobbyState& s, int row, int c);
// A free colour (docs/multiplayer.md "Free colours"): the extreme / distinctness verdict against the other humans'
// colours and, in a co-op mission, the colours the mission's sides show (with a suggestion when it is refused).
formats::ColourVerdict colourVerdict(const LobbyState& s, int row, std::uint32_t rgb);
// The colour a row shows: its free colour, else its preset's base.
std::uint32_t rowRgb(const LobbyPlayer& p);
int firstFreeColour(const LobbyState& s, int row);

class LobbyHost {
public:
    LobbyHost(Transport& t, LobbySettings set, LobbyPlayer host, std::uint64_t rulesHash);
    // The host's fingerprint of its choice, refreshed in changed() whenever the map / mission changes.
    void setContentResolver(ContentResolver r);
    void poll(std::uint64_t nowMs);
    // The host's own edits: change edit() then call changed(); `resetReady`: the clients must agree
    // again (a rule or the map changed).
    LobbyState& edit() { return state_; }
    void changed(bool resetReady);
    const LobbyState& state() const { return state_; }
    bool addComputer();
    void removeRow(int row);  // a computer player, or a human (told "removed by the host")
    void say(const std::string& text);
    // Builds the start (startFromLobby + dataHash), sends START to every client.
    bool start(std::uint32_t seed, std::uint64_t dataHash);
    // The co-op briefing phase (LobbySettings::briefing): clears every "done", tells the clients to show the
    // briefing. The host's own row is set with hostBriefed(). cancelBriefing() returns everybody to the lobby.
    bool beginBriefing();
    void hostBriefed();
    void cancelBriefing();
    // The shared intro movie (LobbySettings::cutscenes == Together): everybody plays it, then reports done; the host's
    // own row is set with hostMovieDone(). Ends the briefing phase. cancelMovies() returns everybody to the lobby.
    bool beginMovies();
    void hostMovieDone();
    void cancelMovies();
    bool started() const { return started_; }
    const game::MpStart& gameStart() const { return start_; }
    NetConfig config() const;
    // Tells the clients the lobby closed (a few times).
    void close();
    std::vector<std::uint8_t> beacon(std::uint16_t port) const;
    const std::vector<std::string>& log() const { return log_; }
    // The file transfer messages (net/file_transfer.hpp) from a row's machine go here instead of the lobby.
    void setTransferHandler(std::function<void(int peer, MsgType, std::span<const std::uint8_t>)> h) { xfer_ = std::move(h); }
    // Command line (--host --players N): start as soon as this many humans are here and ready.
    int autoStart = 0;
    std::uint32_t autoSeed = 1;
    std::uint64_t autoDataHash = 0;

private:
    void send(int row);
    int rowOfPeer(int peer) const;
    void refreshContent();
    std::function<void(int, MsgType, std::span<const std::uint8_t>)> xfer_;
    ContentResolver resolver_;
    std::string contentKey_;
    Transport& t_;
    LobbyState state_;
    std::uint64_t rulesHash_;
    struct Client {
        int peer = -1;
        std::uint32_t chatGot = 0;  // its lines appended so far
        std::uint64_t lastHeard = 0, lastSent = 0;
        std::vector<std::uint8_t> startMsg;
        int player = -1;  // MpStart player index after the start
    };
    std::vector<Client> clients_;
    std::vector<int> kicked_;  // peers removed by the host (their HELLO gets a refusal)
    bool dirty_ = true, started_ = false;
    std::uint32_t readyResetAt_ = 0;  // the version of the last rule change that cleared Ready
    game::MpStart start_;
    std::vector<std::string> log_;
};

class LobbyClient {
public:
    enum class State { Connecting, InLobby, Started, Rejected, TimedOut };
    LobbyClient(Transport& t, int hostPeer, std::string name, std::uint64_t rulesHash, std::uint64_t nowMs,
                std::uint32_t timeoutMs = 30000);
    void poll(std::uint64_t nowMs);
    State state() const { return state_; }
    const std::string& error() const { return error_; }
    const LobbyState& lobby() const { return lobby_; }
    int you() const { return you_; }
    // This computer's row as wanted (sent to the host; the host may refuse a taken colour).
    LobbyPlayer& mine() { return mine_; }
    void changed() { dirty_ = true; }
    void say(const std::string& text);
    bool autoReady = false;  // command line joins: ready at once
    void leave();            // tells the host (a few times)
    // After Started.
    const game::MpStart& gameStart() const { return start_; }
    int player() const { return player_; }
    // The mesh: the transport peer of another player's machine from the address the host sent ("" = unknown);
    // -1 when it cannot be reached directly (its batches then come through the others). UDP: addPeer.
    void setPeerResolver(std::function<int(const std::string&)> r) { resolve_ = std::move(r); }
    // How this machine fingerprints the host's choice (called when the choice changes; the answer goes to the host).
    void setContentResolver(ContentResolver r) { content_ = std::move(r); contentKey_.clear(); }
    // Fingerprint the host's choice again at the next lobby state (a file transfer finished).
    void recheckContent() { contentKey_.clear(); }
    // The file transfer messages (net/file_transfer.hpp) from the host go here instead of the lobby.
    void setTransferHandler(std::function<void(MsgType, std::span<const std::uint8_t>)> h) { xfer_ = std::move(h); }
    int hostPeer() const { return host_; }
    NetConfig config() const;
    void abort(const std::string& reason);

private:
    std::function<int(const std::string&)> resolve_;
    std::function<void(MsgType, std::span<const std::uint8_t>)> xfer_;
    ContentResolver content_;
    std::string contentKey_;
    std::vector<std::string> mesh_;
    Transport& t_;
    int host_;
    std::uint64_t rulesHash_;
    std::uint64_t begin_, lastSent_ = 0, lastHeard_ = 0, pendingUntil_ = 0;
    std::uint32_t timeout_;
    State state_ = State::Connecting;
    std::string error_;
    LobbyState lobby_;
    int you_ = -1;
    LobbyPlayer mine_;
    bool mineInit_ = false, dirty_ = true;
    std::vector<std::string> chat_;  // my lines
    std::uint32_t chatAck_ = 0;
    game::MpStart start_;
    int player_ = -1;
};

}  // namespace d2k::net
