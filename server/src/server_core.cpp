// The OpenD2K online server's logic (server/src/server_core.hpp).

#include "server_core.hpp"
#include "version.hpp"

#include <algorithm>
#include <chrono>
#include <sstream>

namespace opend2k {

namespace {
constexpr std::size_t kListPage = 16;  // rooms per ListReply datagram (~1.3 KB)
}

bool ServerCore::Bucket::take(double cost, double perSecond, double burst, std::uint64_t now) {
    if (tokens < 0) {
        tokens = burst;
        last = now;
    }
    if (now > last) {
        tokens = std::min(burst, tokens + double(now - last) * perSecond / 1000.0);
        last = now;
    }
    if (tokens < cost) return false;
    tokens -= cost;
    return true;
}

ServerCore::ServerCore(ServerConfig cfg, std::uint64_t seed) : cfg_(std::move(cfg)) {
    if (!seed) {
        std::random_device rd;
        seed = (std::uint64_t(rd()) << 32) ^ rd() ^
               static_cast<std::uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
    }
    rng_.seed(seed);
}

void ServerCore::say(const std::string& line, const Endpoint* who) const {
    if (!log) return;
    log(who && cfg_.logIps ? line + " [" + who->ipStr() + "]" : line);
}

int ServerCore::roomMembers(const std::string& code) const {
    const auto it = rooms_.find(code);
    return it == rooms_.end() ? 0 : static_cast<int>(it->second.members.size());
}

ServerCore::Member* ServerCore::findMember(const ClientRef& ref, Room** room) {
    if (!ref.room) return nullptr;
    for (Member& m : ref.room->members)
        if (m.id == ref.id) {
            if (room) *room = ref.room;
            return &m;
        }
    return nullptr;
}

ServerCore::Member* ServerCore::findMember(const Endpoint& from, Room** room) {
    const auto it = clients_.find(from.key());
    if (it == clients_.end()) return nullptr;
    return findMember(it->second, room);
}

void ServerCore::handle(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out) {
    lastNow_ = std::max(lastNow_, now);
    if (!startedSet_) {
        started_ = now;
        startedSet_ = true;
    }
    const auto type = rvType(d);
    if (!type || !from.valid()) return;
    IpState& ip = ips_[from.ip];
    ip.lastSeen = now;
    // Relay traffic of known members has its own per-member limits; everything else pays the per-IP budget.
    const auto clientIt = clients_.find(from.key());
    const ClientRef* knownClient = clientIt != clients_.end() ? &clientIt->second : nullptr;
    if (!(*type == RvType::RelaySend && knownClient != nullptr) && !ip.control.take(1, cfg_.controlPerS, cfg_.controlBurst, now)) {
        ++counters_.rateLimited;
        return;
    }
    try {
        switch (*type) {
        case RvType::HostRegister: onHostRegister(from, d, now, out); break;
        case RvType::Join: onJoin(from, d, now, out); break;
        case RvType::Leave: onLeave(from, d); break;
        case RvType::List: onList(from, d, out); break;
        case RvType::RelaySend: onRelay(from, d, now, out, knownClient); break;
        case RvType::Status: out.push_back({from, encodeStatusReply(statusText(now))}); break;
        default: break;  // server -> client types, punches: not for us
        }
    } catch (const DecodeError&) {
        // malformed: ignored
    }
}

RoomStateMsg ServerCore::roomState(const Room& r) const {
    RoomStateMsg m;
    m.region = cfg_.region;
    m.code = r.code;
    m.nonce = r.nonce;
    m.you = r.members.empty() ? Endpoint{} : r.members[0].pub;
    for (std::size_t i = 1; i < r.members.size(); ++i) m.members.push_back({r.members[i].id, r.members[i].pub, r.members[i].local});
    return m;
}

JoinStateMsg ServerCore::joinState(const Room& r, const Member& you, const Endpoint& from) const {
    JoinStateMsg m;
    m.region = cfg_.region;
    m.code = r.code;
    m.you = you.id;
    m.nonce = r.nonce;
    m.yourPublic = from;
    m.host = {0, r.members[0].pub, r.members[0].local};
    for (std::size_t i = 1; i < r.members.size(); ++i)
        if (r.members[i].id != you.id) m.peers.push_back({r.members[i].id, r.members[i].pub, r.members[i].local});
    return m;
}

void ServerCore::onHostRegister(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out) {
    const HostRegisterMsg m = decodeHostRegister(d);
    if (m.key == 0) return;
    Room* room = nullptr;
    if (Member* mem = findMember(from, &room)) {
        if (mem->key != m.key) return;  // someone else's address (or a stale client): ignored until it expires
        if (mem->id == 0) {             // the host's refresh / update
            if (room->flags != m.flags) publicListDirty_ = true;
            room->flags = m.flags;
            room->passwordHash = (m.flags & kRoomPassword) ? m.passwordHash : 0;
            room->mode = m.mode;
            room->players = m.players;
            room->maxPlayers = std::max<std::uint8_t>(2, m.maxPlayers);
            room->name = m.name;
            room->map = m.map;
            room->version = m.version;
            if (!room->started && !m.houses.empty()) room->houses = m.houses;
            noteStart(*room, now);
            mem->local = m.local;
            mem->lastHeard = now;
            out.push_back({from, encode(roomState(*room))});
            return;
        }
        removeMember(*room, mem->id, "became a host");
    }
    IpState& ip = ips_[from.ip];
    RoomStateMsg refuse;
    refuse.region = cfg_.region;
    if (static_cast<int>(rooms_.size()) >= cfg_.maxRooms) refuse.error = RvError::ServerFull;
    else if (ip.rooms >= cfg_.maxRoomsPerIp || ip.clients >= cfg_.maxClientsPerIp) refuse.error = RvError::TooManyFromAddress;
    if (refuse.error != RvError::Ok) {
        out.push_back({from, encode(refuse)});
        return;
    }
    Room r;
    for (int tries = 0; tries < 100; ++tries) {
        r.code = makeRoomCode(rng_());
        if (!rooms_.count(r.code)) break;
    }
    if (rooms_.count(r.code)) {
        refuse.error = RvError::ServerFull;
        out.push_back({from, encode(refuse)});
        return;
    }
    r.nonce = rng_() | 1;
    r.created = now;
    r.gameProtocol = m.gameProtocol;
    r.flags = m.flags;
    r.passwordHash = (m.flags & kRoomPassword) ? m.passwordHash : 0;
    r.mode = m.mode;
    r.players = m.players;
    r.maxPlayers = std::max<std::uint8_t>(2, m.maxPlayers);
    r.name = m.name;
    r.map = m.map;
    r.version = m.version;
    r.houses = m.houses;
    Member host;
    host.id = 0;
    host.pub = from;
    host.local = m.local;
    host.key = m.key;
    host.lastHeard = now;
    r.members.push_back(host);
    const std::string code = r.code;
    auto [roomIt, inserted] = rooms_.emplace(code, std::move(r));
    (void)inserted;
    Room& made = roomIt->second;
    clients_[from.key()] = {&made, 0};
    publicListDirty_ = true;
    ++ip.rooms;
    ++ip.clients;
    ++counters_.roomsCreated;
    noteStart(made, now);
    if (cfg_.verbose)
        say("room " + code + " opened (" + ((made.flags & kRoomPublic) ? "public" : "private") + ((made.flags & kRoomPassword) ? ", password" : "") +
                "); rooms " + std::to_string(rooms_.size()),
            &from);
    out.push_back({from, encode(roomState(made))});
}

void ServerCore::onJoin(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out) {
    const JoinMsg m = decodeJoin(d);
    if (m.key == 0) return;
    std::string region, code;  // (a region in front is accepted and ignored: this server holds its rooms by the 6 letters)
    if (!parseRoomCode(m.code, region, code)) code.clear();
    JoinStateMsg reply;
    reply.region = cfg_.region;
    reply.code = code;
    Room* room = nullptr;
    if (Member* mem = findMember(from, &room)) {
        if (mem->key != m.key) return;
        if (room->code == code && mem->id != 0) {  // a joiner's keepalive
            mem->lastHeard = now;
            mem->local = m.local;
            out.push_back({from, encode(joinState(*room, *mem, from))});
            return;
        }
        if (mem->id == 0) hostLeaves(*room, "its host joined another room");
        else removeMember(*room, mem->id, "joined another room");
    }
    IpState& ip = ips_[from.ip];
    auto refuse = [&](RvError e) {
        reply.error = e;
        ++counters_.refusedJoins;
        out.push_back({from, encode(reply)});
    };
    // New joins (and so every guess of a code or password) are limited per address.
    const double perS = cfg_.joinAttemptsPerMin / 60.0, burst = std::max(3.0, cfg_.joinAttemptsPerMin / 4.0);
    if (!ip.joins.take(1, perS, burst, now)) {
        ++counters_.rateLimited;
        return refuse(RvError::RateLimited);
    }
    const auto it = rooms_.find(code);
    if (code.empty() || it == rooms_.end()) return refuse(RvError::NoSuchRoom);
    Room& r = it->second;
    if (r.gameProtocol != m.gameProtocol) return refuse(RvError::VersionMismatch);
    if (r.passwordHash != 0 && r.passwordHash != m.passwordHash) return refuse(RvError::WrongPassword);
    if (!(r.flags & kRoomOpen)) return refuse(RvError::AlreadyStarted);
    const int cap = std::min<int>(cfg_.maxRoomSize, std::max<int>(2, r.maxPlayers));
    if (static_cast<int>(r.members.size()) >= cap || r.nextId == 255) return refuse(RvError::RoomFull);
    if (ip.clients >= cfg_.maxClientsPerIp) return refuse(RvError::TooManyFromAddress);
    Member mem;
    mem.id = r.nextId++;
    mem.pub = from;
    mem.local = m.local;
    mem.key = m.key;
    mem.lastHeard = now;
    r.members.push_back(mem);
    clients_[from.key()] = {&r, mem.id};
    ++ip.clients;
    ++counters_.joins;
    if (cfg_.verbose) say("room " + code + ": player " + std::to_string(mem.id) + " joined (" + std::to_string(r.members.size()) + " in)", &from);
    out.push_back({from, encode(joinState(r, r.members.back(), from))});
    // Tell the host at once (it also hears it with its next refresh).
    out.push_back({r.members[0].pub, encode(roomState(r))});
}

void ServerCore::onLeave(const Endpoint& from, std::span<const std::uint8_t> d) {
    const LeaveMsg m = decodeLeave(d);
    Room* room = nullptr;
    Member* mem = findMember(from, &room);
    if (!mem || mem->key != m.key) return;
    if (mem->id == 0) hostLeaves(*room, "closed by its host");
    else removeMember(*room, mem->id, "left");
}

void ServerCore::onList(const Endpoint& from, std::span<const std::uint8_t> d, std::vector<Outgoing>& out) {
    const ListMsg m = decodeList(d);
    if (publicListDirty_) {
        publicListCache_.clear();
        for (const auto& [code, r] : rooms_)
            if ((r.flags & kRoomPublic) && (r.flags & kRoomOpen)) publicListCache_.push_back(&r);
        std::sort(publicListCache_.begin(), publicListCache_.end(),
                  [](const Room* a, const Room* b) { return a->created > b->created; });  // newest first
        publicListDirty_ = false;
    }
    const auto& listed = publicListCache_;
    ListReplyMsg reply;
    reply.region = cfg_.region;
    reply.total = static_cast<std::uint16_t>(std::min<std::size_t>(listed.size(), 65535));
    reply.offset = m.offset;
    for (std::size_t i = m.offset; i < listed.size() && reply.rooms.size() < kListPage; ++i) {
        const Room& r = *listed[i];
        RoomListing g;
        g.code = r.code;
        g.name = r.name;
        g.map = r.map;
        g.version = r.version;
        g.mode = r.mode;
        g.players = static_cast<std::uint8_t>(std::max<std::size_t>(r.players, r.members.size()));
        g.maxPlayers = r.maxPlayers;
        g.flags = r.flags;
        g.gameProtocol = r.gameProtocol;
        reply.rooms.push_back(std::move(g));
    }
    out.push_back({from, encode(reply)});
}

void ServerCore::onRelay(const Endpoint& from, std::span<const std::uint8_t> d, std::uint64_t now, std::vector<Outgoing>& out,
                         const ClientRef* knownClient) {
    std::size_t at = 0;
    const RelaySendHeader h = decodeRelaySend(d, at);
    Room* room = nullptr;
    Member* mem = knownClient ? findMember(*knownClient, &room) : findMember(from, &room);
    if (!mem || mem->key != h.key || h.to == mem->id) return;
    const std::size_t size = d.size() - at;
    Member* to = nullptr;
    for (Member& x : room->members)
        if (x.id == h.to) to = &x;
    if (!to || (to->id == 0 && room->hostGone)) return;
    mem->lastHeard = now;
    const double bytes = double(size + 28);  // + IP / UDP headers: what the line carries
    // The limits are per link: in the game's mesh every player sends to every other player.
    const double links = double(std::max<std::size_t>(1, room->members.size() - 1));
    if (size > static_cast<std::size_t>(cfg_.relayMaxPacket) ||
        !mem->relayPackets.take(1, cfg_.relayPacketsPerS * links, cfg_.relayPacketsPerS * links, now) ||
        !mem->relayBytes.take(bytes, cfg_.relayKBps * 1024.0 * links, cfg_.relayBurstKB * 1024.0 * links, now) ||
        (cfg_.relayTotalKBps > 0 && !relayTotal_.take(bytes, cfg_.relayTotalKBps * 1024.0, cfg_.relayTotalKBps * 2048.0, now))) {
        ++counters_.relayDropped;
        return;
    }
    ++counters_.relayPackets;
    counters_.relayBytes += size;
    out.push_back({to->pub, encodeRelayData(mem->id, d.subspan(at))});
}

std::int64_t ServerCore::utc() const {
    if (utcNow) return utcNow();
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void ServerCore::noteStart(Room& r, std::uint64_t now) {
    if (r.started || (r.flags & kRoomOpen)) return;
    r.started = true;
    r.startedAt = now;
    gameStats_.gameStarted(utc(), r.mode, r.map, r.houses);
    statsDirty_ = true;
}

void ServerCore::removeMember(Room& r, std::uint8_t id, const char* why) {
    for (std::size_t i = 1; i < r.members.size(); ++i) {
        if (r.members[i].id != id) continue;
        const Endpoint e = r.members[i].pub;
        clients_.erase(e.key());
        if (auto ip = ips_.find(e.ip); ip != ips_.end() && ip->second.clients > 0) --ip->second.clients;
        r.members.erase(r.members.begin() + static_cast<std::ptrdiff_t>(i));
        if (cfg_.verbose) say("room " + r.code + ": player " + std::to_string(id) + " " + why);
        if (r.hostGone && r.members.size() <= 1) closeRoom(r.code, "empty (its host had left)");
        return;
    }
}

void ServerCore::hostLeaves(Room& r, const char* why) {
    if ((r.flags & kRoomOpen) || r.members.size() <= 1 || r.hostGone) {
        closeRoom(r.code, why);
        return;
    }
    // A started game: the others go on (every player links to every player; the relay keeps serving them).
    const Endpoint e = r.members[0].pub;
    clients_.erase(e.key());
    if (auto ip = ips_.find(e.ip); ip != ips_.end()) {
        if (ip->second.clients > 0) --ip->second.clients;
        if (ip->second.rooms > 0) --ip->second.rooms;
    }
    r.hostGone = true;
    if (cfg_.verbose) say("room " + r.code + ": the host left (" + why + "); the game goes on with " + std::to_string(r.members.size() - 1));
}

void ServerCore::closeRoom(const std::string& code, const char* why) {
    const auto it = rooms_.find(code);
    if (it == rooms_.end()) return;
    if (it->second.started) {  // the game is over (everybody left, or the room expired)
        const std::uint64_t at = std::max(lastNow_, it->second.startedAt);
        gameStats_.gameEnded((at - it->second.startedAt) / 1000);
        statsDirty_ = true;
    }
    for (std::size_t i = it->second.hostGone ? 1 : 0; i < it->second.members.size(); ++i) {
        const Endpoint e = it->second.members[i].pub;
        clients_.erase(e.key());
        if (auto ip = ips_.find(e.ip); ip != ips_.end()) {
            if (ip->second.clients > 0) --ip->second.clients;
            if (i == 0 && ip->second.rooms > 0) --ip->second.rooms;
        }
    }
    rooms_.erase(it);
    publicListDirty_ = true;
    if (cfg_.verbose) say("room " + code + " " + why + "; rooms " + std::to_string(rooms_.size()));
}

void ServerCore::tick(std::uint64_t now) {
    lastNow_ = std::max(lastNow_, now);
    if (!startedSet_) {
        started_ = now;
        startedSet_ = true;
    }
    const std::uint64_t idle = std::uint64_t(cfg_.roomIdleTimeoutS) * 1000, memberIdle = std::uint64_t(cfg_.memberTimeoutS) * 1000,
                        maxAge = std::uint64_t(cfg_.roomMaxAgeH) * 3600 * 1000;
    std::vector<std::pair<std::string, const char*>> close;
    std::vector<std::string> hostLost;
    std::vector<std::pair<std::string, std::uint8_t>> timedOut;
    for (auto& [code, r] : rooms_) {
        if (now - r.created > maxAge) close.emplace_back(code, "expired (too old)");
        else if (!r.hostGone && now - r.members[0].lastHeard > idle) {
            // A silent host: a lobby closes; a started game goes on for the others (hostLeaves decides).
            hostLost.push_back(code);
        } else {
            for (std::size_t i = 1; i < r.members.size(); ++i)
                if (now - r.members[i].lastHeard > memberIdle) timedOut.emplace_back(code, r.members[i].id);
        }
    }
    // (changed after the loop: removing the last player of a hostless game closes its room)
    for (const auto& [code, id] : timedOut)
        if (auto it = rooms_.find(code); it != rooms_.end()) removeMember(it->second, id, "timed out");
    for (const auto& [code, why] : close) closeRoom(code, why);
    for (const std::string& code : hostLost)
        if (auto it = rooms_.find(code); it != rooms_.end()) hostLeaves(it->second, "expired (host silent)");
    for (auto it = ips_.begin(); it != ips_.end();) {
        if (it->second.clients == 0 && it->second.rooms == 0 && now - it->second.lastSeen > 120000) it = ips_.erase(it);
        else ++it;
    }
}

ServerStats ServerCore::stats(std::uint64_t now) const {
    ServerStats s = counters_;
    s.uptimeS = startedSet_ && now > started_ ? (now - started_) / 1000 : 0;
    s.rooms = static_cast<int>(rooms_.size());
    for (const auto& [code, r] : rooms_) {
        if ((r.flags & kRoomPublic) && (r.flags & kRoomOpen)) ++s.publicRooms;
        if (r.started) ++s.gamesRunning;
        else ++s.lobbiesOpen;
    }
    s.clients = static_cast<int>(clients_.size());
    s.ips = static_cast<int>(ips_.size());
    return s;
}

std::string ServerCore::statusText(std::uint64_t now) const {
    const ServerStats s = stats(now);
    std::ostringstream o;
    o << "opend2k-server " << OPEND2K_SERVER_VERSION_STR << "\nstatus=ok\nregion=" << cfg_.region
      << "\nfull=" << (s.rooms >= cfg_.maxRooms ? 1 : 0) << "\nprotocol=" << int(kRendezvousVersion) << "\nuptime_s=" << s.uptimeS
      << "\nrooms=" << s.rooms << "\npublic_rooms=" << s.publicRooms << "\nclients=" << s.clients << "\nrooms_created=" << s.roomsCreated
      << "\njoins=" << s.joins << "\nrefused_joins=" << s.refusedJoins << "\nrate_limited=" << s.rateLimited << "\nrelay_packets=" << s.relayPackets
      << "\nrelay_bytes=" << s.relayBytes << "\nrelay_dropped=" << s.relayDropped << "\n";
    // Aggregate statistics (stats.hpp): counts only. Lists are "key_N=COUNT:NAME", most played first.
    const GameStats& g = gameStats_;
    const std::int64_t t = utc();
    o << "players_online=" << s.clients << "\nlobbies_open=" << s.lobbiesOpen << "\ngames_running=" << s.gamesRunning
      << "\ngames_today=" << g.gamesToday(t) << "\ngames_week=" << g.gamesThisWeek(t) << "\ngames_total=" << g.total
      << "\nmode_versus=" << g.modes[0] << "\nmode_coop_skirmish=" << g.modes[1] << "\nmode_coop_campaign=" << g.modes[2]
      << "\nhouse_atreides=" << g.houses[0] << "\nhouse_harkonnen=" << g.houses[1] << "\nhouse_ordos=" << g.houses[2]
      << "\nhouse_other=" << g.houses[3] << "\navg_game_s=" << g.averageGameS() << "\ntimed_games=" << g.timedGames << "\n";
    int i = 0;
    for (const auto& [name, n] : GameStats::top(g.maps, 10)) o << "top_map_" << ++i << "=" << n << ":" << name << "\n";
    i = 0;
    for (const auto& [name, n] : GameStats::top(g.missions, 10)) o << "top_mission_" << ++i << "=" << n << ":" << name << "\n";
    return o.str();
}

}  // namespace opend2k
