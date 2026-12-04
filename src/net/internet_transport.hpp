#pragma once
// Internet play (docs/online-play.md): a Transport whose peers are found through the OpenD2K online
// server (server/, opend2k-server). One UDP socket carries everything, so the NAT mapping the
// server sees is the one the peers punch through:
//   - the host registers a room (public: listed; private: joined by its 6-letter code / invite
//     link, optional password); a joiner joins by code. The server tells each side the other's
//     public address and LAN addresses.
//   - both sides send Punch probes to those addresses; a probe answered by an ack = a direct path.
//   - until then, and for good when no ack comes within the punch window (a few seconds) or a direct
//     path goes silent, the datagrams go through the server's relay.
// The lockstep (NetSession) and the lobby (LobbyHost / LobbyClient) use it like UdpTransport: the
// host's peers appear as players join, the joiner's host is peer 0. The game is a mesh (every player
// links to every player, docs/multiplayer.md section 12): the server also tells each joiner about the
// other joiners, they punch to each other the same way, and the relay forwards between any two members
// of the room. The START mesh table names a machine by its room member id ("member#3", meshAddress);
// a joiner turns that into a peer with peerForMember (meshResolver). No SDL; the clock is
// std::chrono::steady_clock unless a test sets another.

#include "net/transport.hpp"

#include "common/rendezvous.hpp"
#include "common/udp_socket.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace d2k::net {


struct OnlineRoom {
    std::string name, map, version, password;  // password "" = none
    bool isPublic = true;
    bool open = true;  // in the lobby (false: started, no more joiners, not listed)
    std::uint8_t mode = 0, players = 1, maxPlayers = 2;
    std::vector<std::uint8_t> houses;  // the human players' houses (0 Atreides, 1 Harkonnen, 2 Ordos): for the server's aggregate stats only
};

// "Online server not available (play.opend2k.com:47200)" - the one message for an unreachable server.
std::string onlineServerUnavailable(const std::string& server);

class InternetTransport final : public Transport {
public:
    enum class Status { Idle, Connecting, Ready, Failed };
    enum class Path { Pending, Direct, Relay };
    using Clock = std::function<std::uint64_t()>;

    InternetTransport();
    ~InternetTransport() override;  // tells the server it left
    InternetTransport(const InternetTransport&) = delete;
    InternetTransport& operator=(const InternetTransport&) = delete;

    // Resolves the server ("host[:port]") and binds a UDP socket on any port. False + `error`.
    bool open(const std::string& server, std::string& error);
    // Host: registers the room (resent as the keepalive); roomCode() once Ready.
    void host(const OnlineRoom& room);
    // Host: what the list shows (players / maximum) and whether joiners are still taken.
    void updateRoom(int players, int maxPlayers, bool open);
    // Host: the lobby's mode / map title / humans' houses as they are now (the server counts them when the game starts;
    // no names or addresses). Sent with every registration refresh.
    void setRoomDetails(std::uint8_t mode, const std::string& map, const std::vector<std::uint8_t>& houses);
    const OnlineRoom& room() const { return room_; }
    // Join a room by its code ("K7QZ3M" or "EU-K7QZ3M"; the caller picked the region's server, net/online_regions.hpp).
    // The host is peer 0 (sends before Ready are dropped).
    void join(const std::string& code, const std::string& password);
    void leave();

    Status status() const { return status_; }
    const std::string& error() const { return error_; }  // Failed: why (server unreachable, wrong password, ...)
    const std::string& roomCode() const { return code_; }   // the 6 letters
    const std::string& region() const { return region_; }   // the server's region ("" = none)
    std::string displayCode() const { return opend2k::displayRoomCode(region_, code_); }  // "EU-K7QZ3M"
    const std::string& server() const { return serverName_; }
    bool isHost() const { return role_ == Role::Host; }
    bool roomPublic() const { return room_.isPublic; }
    bool roomHasPassword() const { return !room_.password.empty(); }
    // No answer from the server for a while (the game goes on over direct paths; relayed peers stall).
    bool serverLost() const;
    Path path(int peer) const;
    std::string pathSummary() const;  // "direct", "relay", "direct 2, relay 1", "connecting"
    // Round-trip time to a peer in ms over its current path (probes once a second; -1 = not measured yet).
    int rttMs(int peer) const;
    int peerCount() const { return static_cast<int>(peers_.size()); }
    std::uint64_t relayedBytes() const { return relayedBytes_; }
    std::uint64_t directBytes() const { return directBytes_; }

    // No punching at all: every peer goes through the relay. The setting "Connection: Always use server relay"
    // (players whose routers misbehave), --mp-no-punch, D2K_NET_NO_PUNCH=1; the tests use it to play behind
    // simulated NATs that let no direct datagram through (it also drops every direct datagram that arrives).
    void setPunchEnabled(bool on) { punch_ = on; }
    void setPunchWindowMs(std::uint32_t ms) { punchWindowMs_ = ms; }
    void setClock(Clock c) { clock_ = std::move(c); }

    void send(int peer, std::span<const std::uint8_t> datagram) override;
    bool receive(int& peer, std::vector<std::uint8_t>& datagram) override;
    std::string peerName(int peer) const override;
    // The mesh: "member#N" (N = the room member id the server gave that machine; the host is member 0).
    std::string meshAddress(int peer) const override;
    bool relayed(int peer) const override { return path(peer) != Path::Direct; }
    // The peer of room member `member` (made when not known yet: relayed at once, punched once the server sends its
    // addresses); -1 for this machine itself or before the room is joined.
    int peerForMember(int member);
    std::uint8_t memberId() const { return myId_; }
    int memberOf(int peer) const;  // -1 = no such peer
    // The resolver for LobbyClient::setPeerResolver: "member#N" -> peerForMember(N), else -1.
    std::function<int(const std::string&)> meshResolver();
    // Timers (keepalives, punch probes, fallbacks); receive() calls it too.
    void service();

private:
    enum class Role { None, Host, Join };
    struct Peer {
        std::uint8_t member = 0;
        bool known = false;  // addresses known (punching can start)
        opend2k::Endpoint pub, direct;
        std::vector<opend2k::Endpoint> local;
        Path path = Path::Pending;
        std::uint64_t punchStart = 0, lastProbe = 0, lastDirectRecv = 0, lastRelayProbe = 0;
        int rttDirect = -1, rttRelay = -1;
    };
    std::uint64_t now() const;
    void sendServer(const std::vector<std::uint8_t>& d);
    void sendRegistration();
    void onServer(std::span<const std::uint8_t> d, int& peer, std::vector<std::uint8_t>& out, bool& delivered);
    void onPunch(const opend2k::Endpoint& from, std::span<const std::uint8_t> d, bool viaRelay);
    void probe(Peer& p, bool viaRelay);
    int peerOfMember(std::uint8_t member, bool create);
    void learn(int peer, const opend2k::MemberInfo& info);
    const std::vector<opend2k::Endpoint>& localCandidates();
    void fail(const std::string& why);

    opend2k::UdpSocket sock_;
    opend2k::Endpoint server_;
    std::string serverName_;
    Clock clock_;
    Role role_ = Role::None;
    Status status_ = Status::Idle;
    std::string error_, code_, joinCode_, region_;
    std::uint64_t key_ = 0, nonce_ = 0, passwordHash_ = 0;
    std::uint8_t myId_ = 0;
    OnlineRoom room_;
    bool roomDirty_ = false, punch_ = true, left_ = false;
    std::uint32_t punchWindowMs_ = 4000;
    std::uint64_t started_ = 0, lastServerSend_ = 0, lastServerHeard_ = 0, lastService_ = 0;
    std::vector<Peer> peers_;
    std::uint64_t relayedBytes_ = 0, directBytes_ = 0;
    std::vector<opend2k::Endpoint> localCandidatesCache_;
    std::uint64_t localCandidatesAt_ = 0;
    std::vector<std::uint8_t> buf_;
};

}  // namespace d2k::net
