#pragma once
// The OpenD2K online server's logic (docs/online-play.md): rooms (public / private with a code and
// an optional password), the public game list, the address exchange for NAT punch-through, the UDP
// relay, and the abuse limits. Pure: datagrams in, datagrams out, the caller's clock - no sockets
// (server/src/main.cpp runs it on a UdpSocket; server/tests/server_test.cpp drives it directly).
//
// Privacy: addresses live only in memory, as long as a room or member exists; nothing is written to
// disk. The log carries room codes and counts, never game or player names, and IPs only with log_ips.

#include "../common/rendezvous.hpp"
#include "config.hpp"
#include "stats.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <random>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace opend2k {

struct Outgoing {
    Endpoint to;
    std::vector<std::uint8_t> data;
};

struct ServerStats {
    std::uint64_t uptimeS = 0;
    int rooms = 0, publicRooms = 0, clients = 0, ips = 0;
    std::uint64_t relayPackets = 0, relayBytes = 0, relayDropped = 0;
    std::uint64_t roomsCreated = 0, joins = 0, refusedJoins = 0, rateLimited = 0;
    int lobbiesOpen = 0, gamesRunning = 0;  // rooms still in the lobby / rooms whose game has started
};

class ServerCore {
public:
    explicit ServerCore(ServerConfig cfg, std::uint64_t seed = 0);
    ServerCore(const ServerCore&) = delete;
    ServerCore& operator=(const ServerCore&) = delete;
    ServerCore(ServerCore&&) = delete;
    ServerCore& operator=(ServerCore&&) = delete;

    // One received datagram: appends the answers / forwarded datagrams to `out`.
    void handle(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t nowMs, std::vector<Outgoing>& out);
    // Expiry of silent hosts / members and old rooms (call about once a second).
    void tick(std::uint64_t nowMs);

    ServerStats stats(std::uint64_t nowMs) const;
    std::string statusText(std::uint64_t nowMs) const;
    const ServerConfig& config() const { return cfg_; }
    std::function<void(const std::string&)> log;  // one line per event (none when empty)
    // The wall clock in seconds since 1970 (UTC), for the stats' day / week buckets (tests set their own).
    std::function<std::int64_t()> utcNow;

    // Aggregate game statistics (stats.hpp): no per-player data. `statsDirty()` = changed since the last `statsSaved()`.
    const GameStats& gameStats() const { return gameStats_; }
    void setGameStats(GameStats g) { gameStats_ = std::move(g); }
    bool statsDirty() const { return statsDirty_; }
    void statsSaved() { statsDirty_ = false; }

    // Tests.
    bool hasRoom(const std::string& code) const { return rooms_.count(code) != 0; }
    int roomMembers(const std::string& code) const;

private:
    struct Bucket {
        double tokens = -1;
        std::uint64_t last = 0;
        bool take(double cost, double perSecond, double burst, std::uint64_t now);
    };
    struct Member {
        std::uint8_t id = 0;
        Endpoint pub;
        std::vector<Endpoint> local;
        std::uint64_t key = 0, lastHeard = 0;
        Bucket relayBytes, relayPackets;
    };
    struct Room {
        std::string code;
        std::uint64_t nonce = 0, passwordHash = 0, created = 0;
        std::uint32_t gameProtocol = 0;
        std::uint8_t flags = 0, mode = 0, players = 1, maxPlayers = 2, nextId = 1;
        std::string name, map, version;
        std::vector<Member> members;  // [0] = the host
        // The host left a started game (or went silent): the others play on (the game is a mesh) and keep relaying
        // to each other; members[0] stays as a placeholder (not a client any more, nothing is relayed to it).
        bool hostGone = false;
        // The game started (the room left the lobby): when, for the length statistic; the humans' houses as reported.
        bool started = false;
        std::uint64_t startedAt = 0;
        std::vector<std::uint8_t> houses;
    };
    struct ClientRef {
        Room* room = nullptr;
        std::uint8_t id = 0;
    };
    struct IpState {
        Bucket control, joins;
        int clients = 0, rooms = 0;
        std::uint64_t lastSeen = 0;
    };

    void onHostRegister(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out);
    void onJoin(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out);
    void onLeave(const Endpoint& from, std::span<const std::uint8_t> d);
    void onList(const Endpoint& from, std::span<const std::uint8_t> d, std::vector<Outgoing>& out);
    void onRelay(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out,
                 const ClientRef* knownClient = nullptr);
    Member* findMember(const Endpoint& from, Room** room);
    Member* findMember(const ClientRef& ref, Room** room);
    void removeMember(Room& r, std::uint8_t id, const char* why);
    void closeRoom(const std::string& code, const char* why);
    // The host leaves: a room still in the lobby closes; a started game with other players goes on without it.
    void hostLeaves(Room& r, const char* why);
    // After a registration changed the room: counts the game once when the room leaves the lobby.
    void noteStart(Room& r, std::uint64_t now);
    std::int64_t utc() const;
    RoomStateMsg roomState(const Room& r) const;
    JoinStateMsg joinState(const Room& r, const Member& you, const Endpoint& from) const;
    void say(const std::string& line, const Endpoint* who = nullptr) const;

    ServerConfig cfg_;
    std::mt19937_64 rng_;
    std::uint64_t started_ = 0, lastNow_ = 0;  // lastNow_: the newest clock value seen (closeRoom has no clock argument)
    bool startedSet_ = false;
    std::map<std::string, Room> rooms_;
    mutable std::vector<const Room*> publicListCache_;
    mutable bool publicListDirty_ = true;
    std::unordered_map<std::uint64_t, ClientRef> clients_;  // Endpoint::key() -> room + member
    std::unordered_map<std::uint32_t, IpState> ips_;
    Bucket relayTotal_;
    ServerStats counters_;
    GameStats gameStats_;
    bool statsDirty_ = false;
};

}  // namespace opend2k
