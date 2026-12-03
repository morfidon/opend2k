#pragma once
// OpenD2K network messages (docs/multiplayer.md "Phase B: wire protocol"). Every datagram starts
// with the magic "D2KN" and a type byte. HELLO and REJECT keep their layout in every protocol
// version, so a peer with another version still gets a readable "version mismatch" answer.

#include "game/lockstep.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace d2k::net {

// The network protocol: the lockstep packets + the game start / order encoding (kMpProtocol).
inline constexpr std::uint32_t kNetProtocol = 2003 + game::kMpProtocol;
inline constexpr std::uint32_t kNetMagic = 0x4E4B3244;  // "D2KN"

enum class MsgType : std::uint8_t {
    Hello = 1,    // join -> host: protocol, rules fingerprint, name (resent until answered)
    Welcome = 2,  // host -> join: your player slot, joined / needed (waiting for more players)
    Reject = 3,   // host -> join: why not (version, data, full, already started)
    Start = 4,    // host -> join: your player index + the MpStart (encodeStart)
    Tick = 5,     // lockstep: acks, order batches, sync hashes, leave / desync status, chat
    Abort = 6,    // join -> host: could not start the game (e.g. the map differs); the slot leaves
    // Phase C (net/lobby.hpp):
    LobbyState = 7,   // host -> join: the whole lobby (players, rules, chat), your row; on change + every 500 ms
    LobbyClient = 8,  // join -> host: my row (name, house, colour, team, start, ready) + my unacknowledged chat
    Query = 9,        // anyone -> host port (LAN broadcast): "who hosts a game here?"
    Beacon = 10,      // host -> LAN (broadcast) / the asker: an OpenD2K game is open here
    // In-lobby transfer of community content (net/file_transfer.hpp, kMpProtocol 7):
    XferRequest = 11,  // join -> host: send me the offer (stage 0) / these files (stage 1) of fingerprint F
    XferOffer = 12,    // host -> join: the offer's size, or why nothing can be sent
    XferChunk = 13,    // host -> join: one numbered piece of a stage's byte stream
    XferAck = 14,      // join -> host: every piece below N + a bitmap of the next 256
    XferCancel = 15,   // either way: stop (why)
    XferDone = 16,     // join -> host: every file arrived and passed its checks
};
inline constexpr std::uint8_t kLastMsgType = 16;
inline bool isTransferMessage(MsgType t) { return t >= MsgType::XferRequest && t <= MsgType::XferDone; }

std::optional<MsgType> messageType(std::span<const std::uint8_t> d);  // nullopt: not ours

struct HelloMsg {
    std::uint32_t protocol = kNetProtocol;
    std::uint64_t rulesHash = 0;
    std::string name;
};
struct WelcomeMsg {
    int player = 0, joined = 0, needed = 0;
};
struct StartMsg {
    int player = 0;
    game::MpStart start;
    // The mesh (lobby starts): per MpStart player, the address the host knows that player's machine by
    // ("@host" = the host itself, "" = a computer player / nobody) - the joiner links to every other player.
    std::vector<std::string> mesh;
};
inline constexpr const char* kMeshHost = "@host";

std::vector<std::uint8_t> encodeHello(const HelloMsg& m);
std::vector<std::uint8_t> encodeWelcome(const WelcomeMsg& m);
std::vector<std::uint8_t> encodeReject(const std::string& reason);
std::vector<std::uint8_t> encodeStartMsg(int player, const game::MpStart& s, const std::vector<std::string>& mesh = {});
std::vector<std::uint8_t> encodeAbort(int player, const std::string& reason);
// Decoders throw game::SaveError on malformed data.
HelloMsg decodeHello(std::span<const std::uint8_t> d);
WelcomeMsg decodeWelcome(std::span<const std::uint8_t> d);
std::string decodeReject(std::span<const std::uint8_t> d);
StartMsg decodeStartMsg(std::span<const std::uint8_t> d);
std::pair<int, std::string> decodeAbort(std::span<const std::uint8_t> d);

}  // namespace d2k::net
