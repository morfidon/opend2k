// Internet play transport: rendezvous, NAT punch-through and relay fallback
// (net/internet_transport.hpp, docs/online-play.md).

#include "net/internet_transport.hpp"

#include "net/protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <random>

namespace d2k::net {

using opend2k::Endpoint;
using opend2k::RvType;

namespace {
constexpr std::uint64_t kConnectResendMs = 400;   // register / join resent while waiting for the server
constexpr std::uint64_t kConnectTimeoutMs = 5000; // no answer: "Online server not available"
constexpr std::uint64_t kKeepaliveMs = 2000;      // register / join refresh once connected
constexpr std::uint64_t kServerLostMs = 15000;
constexpr std::uint64_t kProbeMs = 150;           // punch probes while punching
constexpr std::uint64_t kReprobeMs = 1000;        // a relayed peer keeps being probed: an ack brings it back to direct
constexpr std::uint64_t kDirectSilentMs = 5000;   // a direct path silent this long falls back to the relay

std::uint64_t randomKey() {
    std::random_device rd;
    std::uint64_t k = (std::uint64_t(rd()) << 32) ^ rd() ^
                      static_cast<std::uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
    return k ? k : 1;
}
}  // namespace

std::string onlineServerUnavailable(const std::string& server) { return "Online server not available (" + server + ")"; }

InternetTransport::InternetTransport() : key_(randomKey()) {
    if (const char* e = std::getenv("D2K_NET_NO_PUNCH"); e && *e && *e != '0') punch_ = false;
}

InternetTransport::~InternetTransport() { leave(); }

std::uint64_t InternetTransport::now() const {
    if (clock_) return clock_();
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

bool InternetTransport::open(const std::string& server, std::string& error) {
    serverName_ = server;
    std::string e;
    if (!opend2k::resolveEndpoint(server, opend2k::kDefaultServerPort, server_, e)) {
        error = onlineServerUnavailable(server) + ": " + e;
        return false;
    }
    if (!sock_.open(0, error)) return false;
    return true;
}

const std::vector<Endpoint>& InternetTransport::localCandidates() {
    const std::uint64_t t = now();
    const std::uint16_t port = sock_.localPort();
    // Refresh only on first use, if the local port changed, or every 60 s (avoids synchronous
    // GetAdaptersAddresses / getifaddrs OS syscalls every 2 s keepalive on the main game thread).
    const bool portChanged = !localCandidatesCache_.empty() && localCandidatesCache_[0].port != port;
    if (localCandidatesAt_ == 0 || portChanged || t - localCandidatesAt_ >= 60000) {
        localCandidatesCache_.clear();
        for (std::uint32_t ip : opend2k::localIPv4Addresses()) {
            if (localCandidatesCache_.size() >= static_cast<std::size_t>(opend2k::kMaxLocalCandidates)) break;
            localCandidatesCache_.push_back(Endpoint{ip, port});
        }
        localCandidatesAt_ = t ? t : 1;
    }
    return localCandidatesCache_;
}

void InternetTransport::fail(const std::string& why) {
    status_ = Status::Failed;
    error_ = why;
}

void InternetTransport::sendServer(const std::vector<std::uint8_t>& d) {
    sock_.sendTo(server_, d);
    lastServerSend_ = now();
}

void InternetTransport::sendRegistration() {
    if (role_ == Role::Host) {
        opend2k::HostRegisterMsg m;
        m.key = key_;
        m.gameProtocol = kNetProtocol;
        m.flags = static_cast<std::uint8_t>((room_.isPublic ? opend2k::kRoomPublic : 0) | (room_.open ? opend2k::kRoomOpen : 0) |
                                            (room_.password.empty() ? 0 : opend2k::kRoomPassword));
        m.passwordHash = passwordHash_;
        m.mode = room_.mode;
        m.players = room_.players;
        m.maxPlayers = room_.maxPlayers;
        m.name = room_.name;
        m.map = room_.map;
        m.version = room_.version;
        m.houses = room_.houses;
        m.local = localCandidates();
        sendServer(opend2k::encode(m));
    } else if (role_ == Role::Join) {
        opend2k::JoinMsg m;
        m.key = key_;
        m.gameProtocol = kNetProtocol;
        m.code = joinCode_;
        m.passwordHash = passwordHash_;
        m.local = localCandidates();
        sendServer(opend2k::encode(m));
    }
    roomDirty_ = false;
}

void InternetTransport::host(const OnlineRoom& room) {
    role_ = Role::Host;
    room_ = room;
    passwordHash_ = opend2k::passwordHash(room.password);
    status_ = Status::Connecting;
    started_ = now();
    sendRegistration();
}

void InternetTransport::updateRoom(int players, int maxPlayers, bool open) {
    const auto p = static_cast<std::uint8_t>(std::clamp(players, 0, 255)), m = static_cast<std::uint8_t>(std::clamp(maxPlayers, 0, 255));
    if (p == room_.players && m == room_.maxPlayers && open == room_.open) return;
    room_.players = p;
    room_.maxPlayers = m;
    room_.open = open;
    roomDirty_ = true;
}

void InternetTransport::setRoomDetails(std::uint8_t mode, const std::string& map, const std::vector<std::uint8_t>& houses) {
    if (mode == room_.mode && map == room_.map && houses == room_.houses) return;
    room_.mode = mode;
    room_.map = map;
    room_.houses = houses;
    roomDirty_ = true;
}

void InternetTransport::join(const std::string& code, const std::string& password) {
    role_ = Role::Join;
    std::string region;
    if (!opend2k::parseRoomCode(code, region, joinCode_)) joinCode_.clear();
    code_ = joinCode_;
    region_ = region;
    passwordHash_ = opend2k::passwordHash(password);
    status_ = Status::Connecting;
    started_ = now();
    peers_.clear();
    peers_.push_back(Peer{});  // peer 0 = the host (member 0), addresses from the JoinState
    if (joinCode_.empty()) {
        fail("Not a room code: \"" + code + "\" (e.g. EU-K7QZ3M)");
        return;
    }
    sendRegistration();
}

void InternetTransport::leave() {
    if (left_ || role_ == Role::None || !sock_.isOpen()) return;
    left_ = true;
    const auto d = opend2k::encode(opend2k::LeaveMsg{key_});
    sock_.sendTo(server_, d);
    sock_.sendTo(server_, d);
}

bool InternetTransport::serverLost() const { return status_ == Status::Ready && now() - lastServerHeard_ > kServerLostMs; }

InternetTransport::Path InternetTransport::path(int peer) const {
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return Path::Pending;
    return peers_[static_cast<std::size_t>(peer)].path;
}

std::string InternetTransport::pathSummary() const {
    int direct = 0, relay = 0, pending = 0;
    for (const Peer& p : peers_) {
        if (p.path == Path::Direct) ++direct;
        else if (p.path == Path::Relay) ++relay;
        else ++pending;
    }
    if (direct + relay + pending == 0) return "none";
    if (pending && !direct && !relay) return "connecting";
    if (!relay && !pending) return "direct";
    if (!direct && !pending) return "relay";
    std::string s;
    if (direct) s += "direct " + std::to_string(direct);
    if (relay) s += std::string(s.empty() ? "" : ", ") + "relay " + std::to_string(relay);
    if (pending) s += std::string(s.empty() ? "" : ", ") + "connecting " + std::to_string(pending);
    return s;
}

int InternetTransport::peerOfMember(std::uint8_t member, bool create) {
    for (std::size_t i = 0; i < peers_.size(); ++i)
        if (peers_[i].member == member) return static_cast<int>(i);
    // The host has peers for its joiners; a joiner has the host (peer 0) and, for the mesh, the other joiners.
    if (!create || role_ == Role::None || member == myId_ || (role_ == Role::Host && member == 0)) return -1;
    if (role_ == Role::Join && status_ != Status::Ready) return -1;  // (myId_ not known yet)
    Peer p;
    p.member = member;
    peers_.push_back(p);
    return static_cast<int>(peers_.size()) - 1;
}

void InternetTransport::learn(int peer, const opend2k::MemberInfo& info) {
    Peer& p = peers_[static_cast<std::size_t>(peer)];
    p.pub = info.pub;
    p.local = info.local;
    if (!p.known) {
        p.known = true;
        p.punchStart = now();
        p.lastProbe = 0;
    }
}

void InternetTransport::service() {
    const std::uint64_t t = now();
    lastService_ = t;
    if (role_ == Role::None || left_ || status_ == Status::Failed) return;
    if (status_ == Status::Connecting) {
        if (t - started_ > kConnectTimeoutMs) {
            fail(onlineServerUnavailable(serverName_));
            return;
        }
        if (t - lastServerSend_ >= kConnectResendMs) sendRegistration();
    } else if (roomDirty_ || t - lastServerSend_ >= kKeepaliveMs) {
        sendRegistration();
    }
    for (Peer& p : peers_) {
        if (!p.known) continue;
        if (p.path == Path::Direct) {
            // Silent (the NAT mapping went away, the route changed, or the peer is busy loading the game):
            // the relay carries on, and the probes below bring the direct path back when it answers again.
            if (t - p.lastDirectRecv > kDirectSilentMs) {
                p.path = Path::Relay;
                p.lastProbe = 0;
            } else if (t - p.lastProbe >= kReprobeMs) {
                p.lastProbe = t;  // keeps the NAT mapping open and measures the round trip
                sock_.sendTo(p.direct, opend2k::encode(opend2k::PunchMsg{nonce_, myId_, p.member, false, static_cast<std::uint32_t>(t)}));
            }
            continue;
        }
        if (status_ == Status::Ready && t - p.lastRelayProbe >= kReprobeMs) {
            p.lastRelayProbe = t;  // the round trip through the relay
            probe(p, true);
        }
        if (!punch_) {
            p.path = Path::Relay;
            continue;
        }
        if (p.path == Path::Pending && t - p.punchStart > punchWindowMs_) p.path = Path::Relay;
        if (t - p.lastProbe >= (p.path == Path::Pending ? kProbeMs : kReprobeMs)) {
            p.lastProbe = t;
            probe(p, false);
        }
    }
}

void InternetTransport::probe(Peer& p, bool viaRelay) {
    const auto m = opend2k::encode(opend2k::PunchMsg{nonce_, myId_, p.member, false, static_cast<std::uint32_t>(now())});
    if (viaRelay) {
        sock_.sendTo(server_, opend2k::encodeRelaySend(key_, p.member, m));
        return;
    }
    sock_.sendTo(p.pub, m);
    for (const Endpoint& e : p.local)
        if (e != p.pub) sock_.sendTo(e, m);
}

int InternetTransport::rttMs(int peer) const {
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return -1;
    const Peer& p = peers_[static_cast<std::size_t>(peer)];
    return p.path == Path::Direct ? p.rttDirect : p.rttRelay;
}

void InternetTransport::send(int peer, std::span<const std::uint8_t> datagram) {
    if (peer < 0 || peer >= static_cast<int>(peers_.size()) || !sock_.isOpen() || left_) return;
    Peer& p = peers_[static_cast<std::size_t>(peer)];
    if (p.path == Path::Direct) {
        sock_.sendTo(p.direct, datagram);
        directBytes_ += datagram.size();
        return;
    }
    if (status_ != Status::Ready) return;  // the joiner does not know its room yet: the lobby resends
    sock_.sendTo(server_, opend2k::encodeRelaySend(key_, p.member, datagram));
    relayedBytes_ += datagram.size();
}

void InternetTransport::onPunch(const Endpoint& from, std::span<const std::uint8_t> d, bool viaRelay) {
    // (no punch: as a NAT that drops strangers' datagrams - but the relayed round-trip probes still work)
    if ((!punch_ && !viaRelay) || status_ != Status::Ready) return;
    const opend2k::PunchMsg m = opend2k::decodePunch(d);
    if (m.nonce != nonce_ || m.to != myId_ || m.from == myId_) return;
    const int peer = peerOfMember(m.from, false);
    if (peer < 0) return;
    Peer& p = peers_[static_cast<std::size_t>(peer)];
    if (!m.ack) {
        const auto ack = opend2k::encode(opend2k::PunchMsg{nonce_, myId_, m.from, true, m.stamp});
        if (viaRelay) sock_.sendTo(server_, opend2k::encodeRelaySend(key_, m.from, ack));
        else sock_.sendTo(from, ack);
        return;
    }
    const int rtt = static_cast<int>(static_cast<std::uint32_t>(now()) - m.stamp);
    if (viaRelay) {
        p.rttRelay = rtt;
        return;
    }
    p.rttDirect = rtt;
    const std::uint64_t tNow = now();
    if (p.path != Path::Direct) {  // our probe got through and back: a direct path (also after a relay fallback)
        p.path = Path::Direct;
        p.direct = from;
        p.lastDirectRecv = tNow;
    } else if (from == p.direct) {
        p.lastDirectRecv = tNow;
    } else if (tNow - p.lastDirectRecv >= kReprobeMs) {
        // Only switch an already-direct route to an alternate endpoint if the current route has gone quiet,
        // so a slower NAT-hairpin reply never replaces a healthy LAN direct route.
        p.direct = from;
        p.lastDirectRecv = tNow;
    }
}

void InternetTransport::onServer(std::span<const std::uint8_t> d, int& peer, std::vector<std::uint8_t>& out, bool& delivered) {
    const auto type = opend2k::rvType(d);
    if (!type) return;
    lastServerHeard_ = now();
    switch (*type) {
    case RvType::RoomState: {
        if (role_ != Role::Host) return;
        const opend2k::RoomStateMsg m = opend2k::decodeRoomState(d);
        if (m.error != opend2k::RvError::Ok) {
            if (status_ == Status::Connecting) fail(opend2k::rvErrorText(m.error));
            return;
        }
        code_ = m.code;
        region_ = m.region;
        nonce_ = m.nonce;
        myId_ = 0;
        if (status_ == Status::Connecting) status_ = Status::Ready;
        for (const opend2k::MemberInfo& mi : m.members) learn(peerOfMember(mi.id, true), mi);
        break;
    }
    case RvType::JoinState: {
        if (role_ != Role::Join) return;
        const opend2k::JoinStateMsg m = opend2k::decodeJoinState(d);
        if (m.error != opend2k::RvError::Ok) {
            if (status_ == Status::Connecting) fail(opend2k::rvErrorText(m.error));
            return;
        }
        nonce_ = m.nonce;
        myId_ = m.you;
        code_ = m.code;
        region_ = m.region;
        if (status_ == Status::Connecting) status_ = Status::Ready;
        learn(0, m.host);
        for (const opend2k::MemberInfo& mi : m.peers)  // the other joiners (the mesh)
            if (const int p = peerOfMember(mi.id, true); p >= 0) learn(p, mi);
        break;
    }
    case RvType::RelayData: {
        std::size_t at = 0;
        const std::uint8_t from = opend2k::decodeRelayData(d, at);
        const int p = peerOfMember(from, true);
        if (p < 0) return;
        if (opend2k::rvType(d.subspan(at)) == RvType::Punch) {  // a round-trip probe through the relay
            onPunch(server_, d.subspan(at), true);
            return;
        }
        out.assign(d.begin() + static_cast<std::ptrdiff_t>(at), d.end());
        peer = p;
        delivered = true;
        break;
    }
    default: break;
    }
}

bool InternetTransport::receive(int& peer, std::vector<std::uint8_t>& datagram) {
    if (!sock_.isOpen()) return false;
    Endpoint from;
    while (sock_.receiveFrom(from, buf_)) {
        try {
            if (from == server_) {
                bool delivered = false;
                onServer(buf_, peer, datagram, delivered);
                if (delivered) return true;
                continue;
            }
            if (const auto t = opend2k::rvType(buf_)) {
                if (*t == RvType::Punch) onPunch(from, buf_, false);
                continue;
            }
            if (!punch_) continue;  // (no punch: strangers' datagrams never arrive)
            // A game datagram straight from a peer: from its direct path or one of its candidates.
            for (std::size_t i = 0; i < peers_.size(); ++i) {
                Peer& p = peers_[i];
                bool match = p.path == Path::Direct && p.direct == from;
                if (!match && p.known) {
                    match = p.pub == from;
                    for (const Endpoint& e : p.local) match = match || e == from;
                }
                if (!match) continue;
                if (p.path == Path::Direct && p.direct == from) p.lastDirectRecv = now();
                peer = static_cast<int>(i);
                datagram = buf_;
                return true;
            }
        } catch (const opend2k::DecodeError&) {
            // malformed: ignored
        }
    }
    // The timers run once the queue is empty, so a path is never judged silent while its datagrams wait unread.
    if (now() - lastService_ >= 5) service();
    return false;
}

std::string InternetTransport::meshAddress(int peer) const {
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return {};
    return "member#" + std::to_string(peers_[static_cast<std::size_t>(peer)].member);
}

int InternetTransport::memberOf(int peer) const {
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return -1;
    return peers_[static_cast<std::size_t>(peer)].member;
}

int InternetTransport::peerForMember(int member) {
    if (member < 0 || member > 255) return -1;
    return peerOfMember(static_cast<std::uint8_t>(member), true);
}

std::function<int(const std::string&)> InternetTransport::meshResolver() {
    return [this](const std::string& a) {
        const std::string prefix = "member#";
        if (a.rfind(prefix, 0) != 0 || a.size() == prefix.size() || a.size() > prefix.size() + 3) return -1;
        int m = 0;
        for (std::size_t i = prefix.size(); i < a.size(); ++i) {
            if (a[i] < '0' || a[i] > '9') return -1;
            m = m * 10 + (a[i] - '0');
        }
        return peerForMember(m);
    };
}

std::string InternetTransport::peerName(int peer) const {
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return {};
    const Peer& p = peers_[static_cast<std::size_t>(peer)];
    const std::string who = p.member == 0 ? std::string("the host") : "player " + std::to_string(p.member);
    if (p.path == Path::Direct) return who + " (direct)";
    if (p.path == Path::Relay) return who + " (relay)";
    return who + " (room " + displayCode() + ")";
}

}  // namespace d2k::net
