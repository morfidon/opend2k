// The lockstep loop over a Transport (net/net_session.hpp, docs/multiplayer.md "Phase B").

#include "net/net_session.hpp"

#include "game/savegame.hpp"
#include "net/protocol.hpp"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <tuple>

namespace d2k::net {

using game::SaveError;
using game::SaveReader;
using game::SaveWriter;
using game::StampedOrder;

namespace {
constexpr std::size_t kBudget = 1200;       // bytes of batches per datagram (one larger batch may go alone)
constexpr std::size_t kMaxBatchesPerPlayer = 64;
constexpr std::uint64_t kResendMs = 40;     // resend / keep-alive without new data
constexpr std::uint64_t kLeaveLingerMs = 2000;
constexpr std::size_t kSnapshots = 3;
constexpr double kDelayMarginMs = 25;      // the adaptive delay: a frame of slack on each side
double linkBudget(double rtt, double jitter) { return rtt * 0.5 + 2 * jitter; }
using PerfClock = std::chrono::steady_clock;
double elapsedMs(PerfClock::time_point begin) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - begin).count();
}
}  // namespace

NetSession::NetSession(Transport& t, NetConfig cfg, std::uint64_t nowMs)
    : t_(t), cfg_(std::move(cfg)), stamper_(cfg_.start.inputDelay, cfg_.localPlayer) {
    const auto n = static_cast<std::size_t>(players());
    const std::uint32_t base = cfg_.start.startTick;  // a resumed save starts there
    delay_ = std::clamp<std::uint32_t>(cfg_.start.inputDelay, 1, 60);
    stamper_.setInputDelay(delay_);
    lastClosed_ = base + delay_;
    executedTick_ = base;
    lastSyncTick_ = base;
    batches_.resize(n);
    have_.assign(n, base + delay_);  // ticks base+1..base+delay: nobody can have orders there
    leftAt_.assign(n, kNever);
    movieDone_.assign(n, false);
    chat_.resize(n);
    resumeWanted_.assign(n, 0);
    pausesUsed_.assign(n, 0);
    request_.yes.assign(n, false);
    for (std::size_t p = 0; p < n; ++p) {
        const game::MpPlayer& pl = cfg_.start.players[p];
        pausesUsed_[p] = std::max(0, pl.pausesUsed);
        if (pl.human && pl.absent && static_cast<int>(p) != cfg_.localPlayer) leftAt_[p] = base;  // nobody took this seat
    }
    tookOver_.assign(game::kMaxSides, false);
    for (const NetLink& nl : cfg_.links) {
        LinkState l;
        l.link = nl;
        l.ack.assign(n, base + delay_);
        l.chatAck.assign(n, 0);
        l.leftEcho.assign(n, kNever);
        l.lastHeard = nowMs;
        links_.push_back(std::move(l));
    }
    report_.localPlayer = cfg_.localPlayer;
}

const std::string& NetSession::playerName(int p) const {
    static const std::string unknown = "?";
    return p >= 0 && p < players() ? cfg_.start.players[static_cast<std::size_t>(p)].name : unknown;
}

bool NetSession::humanActive(int p) const {
    const auto& pl = cfg_.start.players[static_cast<std::size_t>(p)];
    return pl.human && p < cfg_.start.humanCount();
}

bool NetSession::activeAt(int p, std::uint32_t tick) const {
    return p >= 0 && p < players() && humanActive(p) && leftAt_[static_cast<std::size_t>(p)] >= tick;
}

// --- receiving -----------------------------------------------------------------------------

void NetSession::poll(std::uint64_t now) {
    int peer = -1;
    std::vector<std::uint8_t> d;
    while (t_.receive(peer, d)) {
        const auto type = messageType(d);
        if (!type) continue;
        LinkState* l = nullptr;
        for (LinkState& x : links_)
            if (x.link.peer == peer) l = &x;
        try {
            if (!l) {  // a stranger: the game runs already
                if (cfg_.host && *type == MsgType::Hello) {
                    const auto r = encodeReject("the game has already started");
                    t_.send(peer, r);
                }
                continue;
            }
            switch (*type) {
            case MsgType::Hello:  // its START got lost: again
            case MsgType::LobbyClient:
                if (cfg_.host && !l->link.startMsg.empty()) t_.send(peer, l->link.startMsg);
                break;
            case MsgType::Tick: handleTick(*l, d, now); break;
            case MsgType::Abort:
                if (cfg_.host) {
                    const auto [p, why] = decodeAbort(d);
                    (void)p;  // (the link says who it is)
                    l->lastHeard = now;
                    l->heard = true;
                    markLeft(l->link.player, cfg_.start.startTick + delay_, NetEvent::Kind::PlayerLeft, why);
                }
                break;
            default: break;  // WELCOME / START duplicates after the start
            }
        } catch (const SaveError&) {
            // malformed: ignore (a datagram is never trusted)
        }
    }
    if (pauseClock_) {
        pausedAtMs_ = now;
        pauseClock_ = false;
    }
    // Silent peers.
    if (state_ == State::Ended) return;
    bool anyAlive = false;
    std::vector<int> silent;
    for (LinkState& l : links_) {
        const int p = l.link.player;
        if (leftAt_[static_cast<std::size_t>(p)] != kNever) continue;
        const std::uint64_t limit = l.heard ? cfg_.timeoutMs : cfg_.startTimeoutMs;
        if (now - l.lastHeard < limit) anyAlive = true;
        else silent.push_back(p);
    }
    if (silent.empty() || state_ == State::Desync) return;
    if (!anyAlive && !cfg_.host) {  // nobody hears us: our connection is gone (the host plays on with the others)
        if (state_ == State::Running) end("the connection to the other players was lost");
        return;
    }
    // The lowest player still here and heard (this peer included) drops the silent ones.
    int acting = -1;
    for (int p = 0; p < cfg_.start.humanCount() && p < players() && acting < 0; ++p)
        if (leftAt_[static_cast<std::size_t>(p)] == kNever && std::find(silent.begin(), silent.end(), p) == silent.end()) acting = p;
    if (acting != cfg_.localPlayer) return;
    for (int p : silent) markLeft(p, dropTick(p), NetEvent::Kind::PlayerDropped, "connection lost");
}

std::uint32_t NetSession::dropTick(int player) const {
    // Nobody can have run a tick past what anybody holds of the player's batches; whoever holds the most sends
    // the rest to the others (every link carries every player's batches the neighbour lacks).
    const auto sp = static_cast<std::size_t>(player);
    std::uint32_t L = have_[sp];
    for (const LinkState& l : links_)
        if (l.link.player != player && leftAt_[static_cast<std::size_t>(l.link.player)] == kNever) L = std::max(L, l.ack[sp]);
    return L;
}

void NetSession::handleTick(LinkState& l, std::span<const std::uint8_t> d, std::uint64_t now) {
    SaveReader r(d);
    r.u32();
    r.u8();
    const int from = r.u8();
    const int n = r.u8();
    if (from != l.link.player || n != players()) throw SaveError("net: wrong player table");
    const std::uint32_t stamp = r.u32(), echo = r.u32();
    const std::uint32_t hold = r.u16();
    const std::uint32_t theirTick = r.u32();
    const int reportRtt = r.u16(), reportJitter = r.u16(), reportPeer = r.u8();
    if (reportRtt != 0xffff && (reportPeer >= n || reportPeer == from)) throw SaveError("net: bad link report");
    if (n <= 0 || n > game::kMaxSides) throw SaveError("net: wrong player table");
    std::array<std::uint32_t, game::kMaxSides> theirHave{}, theirLeft{}, theirChat{}, theirResume{};
    for (int i = 0; i < n; ++i) theirHave[static_cast<std::size_t>(i)] = r.u32();
    for (int i = 0; i < n; ++i) theirLeft[static_cast<std::size_t>(i)] = r.u32();
    for (int i = 0; i < n; ++i) theirChat[static_cast<std::size_t>(i)] = r.u32();
    for (int i = 0; i < n; ++i) theirResume[static_cast<std::size_t>(i)] = r.u32();
    const std::uint32_t theirDesync = r.u32();
    const int nh = r.u8();
    std::vector<std::pair<std::uint32_t, std::uint64_t>> hashes;
    for (int i = 0; i < nh; ++i) {
        const std::uint32_t t = r.u32();
        hashes.emplace_back(t, r.u64());
    }
    // Batches.
    const int nb = r.u16();
    struct Got {
        int player;
        std::uint32_t tick;
        Batch batch;
    };
    std::vector<Got> got;
    for (int i = 0; i < nb; ++i) {
        Got g;
        g.player = r.u8();
        g.tick = r.u32();
        const int count = r.u16();
        if (g.player >= n) throw SaveError("net: bad batch player");
        for (int k = 0; k < count; ++k) {
            StampedOrder o;
            o.tick = g.tick;
            o.player = static_cast<std::uint8_t>(g.player);
            o.seq = r.u32();
            o.side = r.u8();
            o.order = game::readOrder(r);
            if (o.side >= game::kMaxSides || o.order.side != o.side) throw SaveError("net: bad order side");
            g.batch.orders.push_back(std::move(o));
        }
        const int nctl = r.u8();
        for (int k = 0; k < nctl; ++k) {
            NetControl c;
            c.kind = r.u8();
            c.arg = r.u8();
            if (c.kind == NetControl::SetDelay) {
                c.from = r.u8();
                c.to = r.u8();
                if (c.from >= n || c.to >= n || c.from == c.to) throw SaveError("net: bad delay link");
            }
            const bool sideArg = c.kind == NetControl::Surrender || c.kind == NetControl::AiTakeover;
            if (c.kind < NetControl::Pause || c.kind > NetControl::MovieDone || (sideArg && c.arg >= game::kMaxSides) ||
                (c.kind == NetControl::SetDelay && (c.arg < 1 || c.arg > 60)))
                throw SaveError("net: bad control");
            g.batch.controls.push_back(c);
        }
        got.push_back(std::move(g));
    }
    // Chat lines.
    const int nc = r.u8();
    std::vector<std::tuple<int, std::uint32_t, std::string>> lines;
    for (int i = 0; i < nc; ++i) {
        const int p = r.u8();
        const std::uint32_t idx = r.u32();
        std::string text = r.str();
        if (p >= n) throw SaveError("net: bad chat author");
        lines.emplace_back(p, idx, std::move(text));
    }
    if (!r.atEnd()) throw SaveError("net: trailing data");

    // The whole packet parsed: apply.
    l.lastHeard = now;
    l.heard = true;
    // Round trip: our stamp came back after `hold` ms at the neighbour.
    if (echo != 0) {
        const std::uint32_t sample = static_cast<std::uint32_t>(now) - echo - hold;
        if (sample < 10000) {
            if (l.srtt < 0) {
                l.srtt = sample;
                l.rttVar = sample / 2.0;
            } else {
                l.rttVar = 0.75 * l.rttVar + 0.25 * std::abs(l.srtt - sample);
                l.srtt = 0.875 * l.srtt + 0.125 * sample;
            }
        }
    }
    l.theirStamp = stamp;
    l.theirStampAt = now;
    l.theirTick = theirTick;
    l.theirTickAt = now;
    l.reportRtt = reportRtt == 0xFFFF ? -1 : reportRtt;
    l.reportJitter = reportJitter;
    l.reportPeer = reportPeer;
    for (int p = 0; p < n; ++p) {
        auto sp = static_cast<std::size_t>(p);
        l.ack[sp] = std::max(l.ack[sp], theirHave[sp]);
        l.chatAck[sp] = std::max(l.chatAck[sp], theirChat[sp]);
        l.leftEcho[sp] = theirLeft[sp];
    }
    for (Got& g : got) {
        const auto sp = static_cast<std::size_t>(g.player);
        if (g.player == cfg_.localPlayer || g.tick <= have_[sp]) continue;  // ours / known
        batches_[sp].emplace(g.tick, std::move(g.batch));
        bool advanced = false;
        while (batches_[sp].count(have_[sp] + 1)) {
            ++have_[sp];
            advanced = true;
        }
        if (advanced) {
            // Wake only other links that actually need third-party bridging; never echo immediately back to `l`.
            const std::uint32_t grace = std::max<std::uint32_t>(2u, delay_ / 2u);
            for (LinkState& other : links_) {
                if (other.link.player == l.link.player || other.link.player == g.player) continue;
                if (other.ack[sp] < executedTick_ || have_[sp] > other.ack[sp] + grace || leftAt_[sp] != kNever)
                    other.dirty = true;
            }
        }
    }
    for (auto& [p, idx, text] : lines) {
        const auto sp = static_cast<std::size_t>(p);
        if (p == cfg_.localPlayer || idx != chat_[sp].size() + 1) continue;  // known, or a gap (comes again)
        chat_[sp].push_back(text);
        if (text.rfind("\x01PING ", 0) == 0) {
            NetEvent e{NetEvent::Kind::Ping, p, {}};
            std::sscanf(text.c_str() + 6, "%d %d", &e.x, &e.y);
            events_.push_back(e);
        } else {
            events_.push_back({NetEvent::Kind::Chat, p, text});
        }
        newData_ = true;
    }
    // Resume requests (max-merged and passed on).
    for (int p = 0; p < n; ++p) {
        auto sp = static_cast<std::size_t>(p);
        if (p != cfg_.localPlayer && theirResume[sp] > resumeWanted_[sp]) {
            resumeWanted_[sp] = theirResume[sp];
            newData_ = true;
        }
    }
    checkResume();
    // Leave / drop decisions travel through the mesh: a player's own leave, or the authority's drop. There is
    // only one origin per player, so the first value heard is the value.
    for (int p = 0; p < n; ++p) {
        const std::uint32_t L = theirLeft[static_cast<std::size_t>(p)];
        if (L == kNever) continue;
        if (p == cfg_.localPlayer) {
            if (leftAt_[static_cast<std::size_t>(p)] == kNever && state_ == State::Running) end("you were dropped from the game");
            continue;
        }
        if (leftAt_[static_cast<std::size_t>(p)] != kNever) continue;
        markLeft(p, L, NetEvent::Kind::PlayerLeft, "");
    }
    // Sync hashes.
    for (const auto& [t, h] : hashes) compare(l, t, h);
    if (theirDesync != 0 && desyncTick_ == 0)
        enterDesync(theirDesync, playerName(l.link.player) + " reports a desync at tick " + std::to_string(theirDesync));
}

void NetSession::compare(LinkState& l, std::uint32_t tick, std::uint64_t theirs) {
    if (tick <= cfg_.start.startTick) return;
    const auto mine = localHashes_.find(tick);
    if (mine == localHashes_.end()) {
        if (tick > lastSyncTick_) l.hashes[tick] = theirs;  // not there yet: compare when we are
        return;
    }
    if (tick <= l.comparedUpTo) return;  // (every packet repeats the last few hashes)
    l.comparedUpTo = tick;
    l.hashes.erase(tick);
    if (mine->second == theirs) {
        ++checks_;
        return;
    }
    char buf[160];
    std::snprintf(buf, sizeof buf, "tick %u: %s has %016llx, %s has %016llx", tick, playerName(cfg_.localPlayer).c_str(),
                  static_cast<unsigned long long>(mine->second), playerName(l.link.player).c_str(),
                  static_cast<unsigned long long>(theirs));
    enterDesync(tick, buf);
}

void NetSession::markLeft(int player, std::uint32_t tick, NetEvent::Kind why, const std::string& reason) {
    auto sp = static_cast<std::size_t>(player);
    if (leftAt_[sp] != kNever) return;
    leftAt_[sp] = tick;  // (agreed: one origin; never below a tick anyone ran with their batch)
    newData_ = true;
    events_.push_back({why, player, reason});
    // A pending pause request may now have every vote it needs: checked in the next step (deterministic).
}

void NetSession::enterDesync(std::uint32_t tick, const std::string& detail) {
    if (desyncTick_ != 0 || state_ == State::Ended) return;
    desyncTick_ = tick;
    state_ = State::Desync;
    newData_ = true;
    report_.tick = tick;
    report_.detail = detail;
    report_.start = game::encodeStart(cfg_.start);
    report_.orders = game::encodeOrders(executed_);
    report_.localHash = hashAt(tick);
    report_.world.clear();
    for (const auto& [t, bytes] : snapshots_)
        if (t <= tick) {
            report_.snapshotTick = t;
            report_.world = bytes;
        }
    events_.push_back({NetEvent::Kind::Desync, -1, detail});
}

void NetSession::end(const std::string& reason) {
    state_ = State::Ended;
    endReason_ = reason;
    events_.push_back({NetEvent::Kind::Ended, -1, reason});
}

// --- ticking -------------------------------------------------------------------------------

void NetSession::collect(game::World& w) {
    executedTick_ = w.gameTicks();
    auto v = stamper_.collect(w);
    if (state_ != State::Running) return;  // (after a leave / desync / end the orders go nowhere)
    // Paused without "orders while paused": the order is not given (the UI blocks input too; this catches the rest).
    if (paused_ && !cfg_.start.ordersWhilePaused()) return;
    pending_.insert(pending_.end(), v.begin(), v.end());
}

bool NetSession::canTick(const game::World& w) const {
    if (state_ != State::Running || paused_ || saveDue_) return false;
    const std::uint32_t T = w.gameTicks() + 1;
    for (int p = 0; p < cfg_.start.humanCount() && p < players(); ++p) {
        if (p == cfg_.localPlayer || !humanActive(p)) continue;
        const auto sp = static_cast<std::size_t>(p);
        if (leftAt_[sp] < T) continue;
        if (have_[sp] < T) return false;
    }
    return true;
}

bool NetSession::canPause(int p) const {
    return p >= 0 && p < players() && (cfg_.start.unlimitedPauses() || pausesUsed_[static_cast<std::size_t>(p)] < cfg_.start.pausesPerPlayer);
}

void NetSession::applyPause(int p) {
    ++pausesUsed_[static_cast<std::size_t>(p)];
    ++pauseEpoch_;
    paused_ = true;
    pausedBy_ = p;
    pausedAtMs_ = 0;
    pauseClock_ = true;
    request_.player = -1;
    voted_ = false;
    events_.push_back({NetEvent::Kind::Paused, p, {}, -1, static_cast<int>(executedTick_)});
    checkResume();  // (someone may have asked already)
}

void NetSession::step(game::World& w) {
    collect(w);
    // Close this player's batches up to gameTicks()+1+delay: the orders and records in the last one, empty
    // ones before it when the delay grew. When it shrank, nothing closes until the tick catches up (the
    // orders wait in pending_; every tick still has exactly one batch from this player).
    const std::uint32_t target = w.gameTicks() + 1 + delay_;
    const auto me = static_cast<std::size_t>(cfg_.localPlayer);
    if (target > lastClosed_) {
        for (std::uint32_t t = lastClosed_ + 1; t < target; ++t) batches_[me][t] = Batch{};
        for (StampedOrder& o : pending_) o.tick = target;
        batches_[me][target] = Batch{std::move(pending_), std::move(pendingControls_)};
        pending_.clear();
        pendingControls_.clear();
        lastClosed_ = target;
        have_[me] = target;
        newData_ = true;
    }

    const std::uint32_t T = w.gameTicks() + 1;
    game::OrderStream s;
    std::vector<std::pair<int, NetControl>> controls;  // (player order: the same on every peer)
    lastTick_.clear();
    for (int p = 0; p < players(); ++p) {
        const auto sp = static_cast<std::size_t>(p);
        if (leftAt_[sp] < T) continue;
        if (auto it = batches_[sp].find(T); it != batches_[sp].end()) {
            s.add(it->second.orders);
            executed_.insert(executed_.end(), it->second.orders.begin(), it->second.orders.end());
            lastTick_.insert(lastTick_.end(), it->second.orders.begin(), it->second.orders.end());
            for (const NetControl& c : it->second.controls) controls.emplace_back(p, c);
        }
    }
    game::sortCanonical(lastTick_);
    // Records that change the World, before the tick's orders (surrender, AI takeover) - game::runMpTick's order.
    for (const auto& [p, c] : controls) {
        if (c.kind != NetControl::Surrender && c.kind != NetControl::AiTakeover) continue;
        if (c.kind == NetControl::Surrender && c.arg != cfg_.start.sideOf(p)) continue;
        const game::MpRecord rec{T, static_cast<std::uint8_t>(p), c.kind, c.arg};
        if (!game::applyMpRecord(w, rec)) continue;
        records_.push_back(rec);
        events_.push_back({c.kind == NetControl::Surrender ? NetEvent::Kind::Surrendered : NetEvent::Kind::AiTakeover, p, {}, c.arg, static_cast<int>(T)});
    }
    if (!sabotage_.empty()) {  // (test hook) orders only this peer runs
        auto orders = s.ordersFor(T);
        orders.insert(orders.end(), sabotage_.begin(), sabotage_.end());
        sabotage_.clear();
        w.injectOrders(orders);
        w.tick();
    } else {
        game::stepWithStream(w, s);
    }
    executedTick_ = w.gameTicks();
    waiting_ = false;
    // Records that apply after the tick, in player order: the delay, a save, pause requests, votes, pauses.
    for (const auto& [p, c] : controls) {
        const auto sp = static_cast<std::size_t>(p);
        switch (c.kind) {
        case NetControl::SetDelay:
            if (c.arg != delay_) {
                if (c.arg > delay_) lastDelayRiseLink_ = {c.from, c.to};
                delay_ = c.arg;
                stamper_.setInputDelay(delay_);
                events_.push_back({NetEvent::Kind::DelayChanged, p, {}, -1, static_cast<int>(delay_), static_cast<int>(T)});
            }
            delayInFlight_ = false;
            break;
        case NetControl::Save:
            // Every peer saves the world exactly as it is after this tick: no tick runs until the caller has.
            if (!saveDue_) events_.push_back({NetEvent::Kind::SaveGame, p, {}, -1, static_cast<int>(executedTick_), 0});
            saveDue_ = true;
            break;
        case NetControl::PauseRequest:
            if (paused_ || request_.player >= 0 || !canPause(p) || c.arg != (pauseEpoch_ & 0xFF)) break;
            request_.player = p;
            request_.tick = T;
            request_.yes.assign(static_cast<std::size_t>(players()), false);
            voted_ = false;
            events_.push_back({NetEvent::Kind::PauseRequested, p, {}, -1, static_cast<int>(T)});
            break;
        case NetControl::PauseVote:
            if (request_.player < 0 || (c.arg & 0x7F) != request_.player || p == request_.player) break;
            if (c.arg & 0x80) {
                request_.yes[sp] = true;
            } else {
                events_.push_back({NetEvent::Kind::PauseDeclined, p, {}, request_.player, static_cast<int>(T)});
                request_.player = -1;
                voted_ = false;
            }
            break;
        case NetControl::MovieDone:
            if (!movieDone_[sp]) {
                movieDone_[sp] = true;
                events_.push_back({NetEvent::Kind::MovieDone, p, {}, -1, static_cast<int>(T)});
            }
            break;
        case NetControl::Pause:
            if (!paused_ && canPause(p) && c.arg == (pauseEpoch_ & 0xFF)) applyPause(p);
            break;
        default: break;
        }
    }
    // A consent request: every other player still in the game said yes -> the pause; no answer in 20 s -> void.
    if (request_.player >= 0 && !paused_) {
        bool all = true;
        for (int p = 0; p < players(); ++p)
            if (p != request_.player && activeAt(p, T) && !request_.yes[static_cast<std::size_t>(p)]) all = false;
        if (all) {
            applyPause(request_.player);
        } else if (T - request_.tick >= 20 * std::max<std::uint32_t>(1, cfg_.ticksPerSecond)) {
            events_.push_back({NetEvent::Kind::PauseDeclined, -1, {}, request_.player, static_cast<int>(T)});
            request_.player = -1;
            voted_ = false;
        }
    }
    checkTakeovers(w);

    // Forget batches every neighbour still in the game has and that have run.
    for (int p = 0; p < players(); ++p) {
        const auto sp = static_cast<std::size_t>(p);
        std::uint32_t keepFrom = executedTick_;
        for (const LinkState& l : links_)
            if (leftAt_[static_cast<std::size_t>(l.link.player)] == kNever) keepFrom = std::min(keepFrom, l.ack[sp]);
        batches_[sp].erase(batches_[sp].begin(), batches_[sp].lower_bound(keepFrom + 1));
    }

    // Sync hash.
    const std::uint32_t every = std::max<std::uint32_t>(1, cfg_.start.syncEvery);
    if (executedTick_ % every == 0) {
        const auto begin = PerfClock::now();
        std::uint64_t h;
        if ((executedTick_ / every) % 4 == 0) {
            game::SaveWriter snapshot;
            if (snapshots_.size() >= kSnapshots) {
                snapshot.data() = std::move(snapshots_.front().second);
                snapshot.data().clear();
                snapshots_.pop_front();
            } else if (!hashScratch_.data().empty()) {
                snapshot.data().reserve(hashScratch_.data().size());
            }
            game::writeSyncAndSnapshot(w, hashScratch_, snapshot);
            snapshots_.emplace_back(executedTick_, std::move(snapshot.data()));
            lastSnapshotMs_ = elapsedMs(begin);  // shared serialization of both views
            const auto hashBegin = PerfClock::now();
            h = game::fnv1a64(hashScratch_.data());
            lastHashMs_ = elapsedMs(hashBegin);
        } else {
            h = game::worldSyncHash(w, hashScratch_);
            lastHashMs_ = elapsedMs(begin);
        }
        localHashes_[executedTick_] = h;
        hashLog_.emplace_back(executedTick_, h);
        lastSyncTick_ = executedTick_;
        while (localHashes_.size() > 16) localHashes_.erase(localHashes_.begin());
        while (snapshots_.size() > kSnapshots) snapshots_.pop_front();
        for (LinkState& l : links_) {
            if (auto it = l.hashes.find(executedTick_); it != l.hashes.end()) {
                const std::uint64_t theirs = it->second;
                l.hashes.erase(it);
                compare(l, executedTick_, theirs);
            }
            l.hashes.erase(l.hashes.begin(), l.hashes.lower_bound(executedTick_));
        }
        newData_ = true;
    }
}

std::uint64_t NetSession::hashAt(std::uint32_t tick) const {
    const auto it = localHashes_.find(tick);
    return it == localHashes_.end() ? 0 : it->second;
}

bool NetSession::peersHave(std::uint32_t tick) const {
    const auto me = static_cast<std::size_t>(cfg_.localPlayer);
    for (const LinkState& l : links_) {
        if (leftAt_[static_cast<std::size_t>(l.link.player)] != kNever) continue;
        if (l.ack[me] < tick) return false;
    }
    return true;
}

// --- sending -------------------------------------------------------------------------------

std::span<const std::uint8_t> NetSession::buildPacket(const LinkState& l, std::uint64_t now, bool periodic) const {
    const int n = players();
    SaveWriter& w = pktScratch_;
    w.data().clear();
    if (w.data().capacity() < kBudget + 256) w.data().reserve(kBudget + 256);
    w.u32(kNetMagic);
    w.u8(static_cast<std::uint8_t>(MsgType::Tick));
    w.u8(static_cast<std::uint8_t>(cfg_.localPlayer));
    w.u8(static_cast<std::uint8_t>(n));
    // Time stamp + the echo of the neighbour's (with how long we held it), our tick, our worst round trip.
    w.u32(static_cast<std::uint32_t>(now) | 1u);  // (never 0: 0 = "no echo")
    w.u32(l.theirStamp);
    w.u16(static_cast<std::uint16_t>(l.theirStamp ? std::min<std::uint64_t>(now - l.theirStampAt, 0xFFFF) : 0));
    w.u32(executedTick_);
    {
        double rtt = -1, jit = 0;
        int peer = 0xff;
        for (const LinkState& x : links_)
            if (leftAt_[static_cast<std::size_t>(x.link.player)] == kNever && x.srtt >= 0) {
                if (rtt < 0 || linkBudget(x.srtt, x.rttVar) > linkBudget(rtt, jit)) {
                    rtt = x.srtt;
                    jit = x.rttVar;
                    peer = x.link.player;
                }
            }
        w.u16(static_cast<std::uint16_t>(rtt < 0 ? 0xFFFF : std::min(rtt, 60000.0)));
        w.u16(static_cast<std::uint16_t>(std::min(jit, 60000.0)));
        w.u8(static_cast<std::uint8_t>(peer));
    }
    for (std::uint32_t v : have_) w.u32(v);
    for (std::uint32_t v : leftAt_) w.u32(v);
    for (const auto& c : chat_) w.u32(static_cast<std::uint32_t>(c.size()));
    for (std::uint32_t v : resumeWanted_) w.u32(v);
    w.u32(desyncTick_);
    // Our last few sync hashes (redundant: one lost packet must not lose a check).
    {
        std::array<std::pair<std::uint32_t, std::uint64_t>, 4> hs;
        std::size_t nhs = 0;
        for (auto it = localHashes_.rbegin(); it != localHashes_.rend() && nhs < hs.size(); ++it) hs[nhs++] = {it->first, it->second};
        w.u8(static_cast<std::uint8_t>(nhs));
        for (std::size_t i = 0; i < nhs; ++i) {
            w.u32(hs[i].first);
            w.u64(hs[i].second);
        }
    }
    // Every batch the neighbour lacks (our own always; third-party only when its direct link looks behind/stalled
    // or the player left), up to the budget.
    const std::size_t countAt = w.data().size();
    w.u16(0);
    int nb = 0;
    bool full = false;
    const std::uint32_t grace = std::max<std::uint32_t>(2u, delay_ / 2u);
    for (int p = 0; p < n && !full; ++p) {
        const auto sp = static_cast<std::size_t>(p);
        if (p == l.link.player) continue;
        // Skip speculative third-party bridging on immediate sends when the direct link looks healthy,
        // but always allow periodic resends to forward batches the neighbour needs for its next tick
        // (prevents deadlock in a ring topology with low inputDelay).
        if (p != cfg_.localPlayer && !periodic && leftAt_[sp] == kNever && l.ack[sp] >= executedTick_ && have_[sp] <= l.ack[sp] + grace) continue;
        std::size_t sent = 0;
        for (auto it = batches_[sp].upper_bound(l.ack[sp]); it != batches_[sp].end() && it->first <= have_[sp]; ++it) {
            if (sent >= kMaxBatchesPerPlayer || it->second.orders.size() > 0xFFFF) break;
            const std::size_t before = w.data().size();
            w.u8(static_cast<std::uint8_t>(p));
            w.u32(it->first);
            w.u16(static_cast<std::uint16_t>(it->second.orders.size()));
            for (const StampedOrder& o : it->second.orders) {
                w.u32(o.seq);
                w.u8(o.side);
                game::writeOrder(w, o.order);
            }
            w.u8(static_cast<std::uint8_t>(std::min<std::size_t>(it->second.controls.size(), 255)));
            for (std::size_t c = 0; c < it->second.controls.size() && c < 255; ++c) {
                w.u8(it->second.controls[c].kind);
                const auto& control = it->second.controls[c];
                w.u8(control.arg);
                if (control.kind == NetControl::SetDelay) {
                    w.u8(control.from);
                    w.u8(control.to);
                }
            }
            if (w.data().size() > kBudget && nb > 0) {  // over: leave it for the next datagram
                w.data().resize(before);
                full = true;
                break;
            }
            ++nb;
            ++sent;
            if (w.data().size() > kBudget) {
                full = true;
                break;
            }
        }
    }
    w.data()[countAt] = static_cast<std::uint8_t>(nb & 0xFF);
    w.data()[countAt + 1] = static_cast<std::uint8_t>(nb >> 8);
    // Chat lines it lacks (a few per datagram).
    {
        std::array<std::tuple<int, std::uint32_t, const std::string*>, 8> cs;
        std::size_t ncs = 0;
        for (int p = 0; p < n && ncs < cs.size(); ++p) {
            const auto sp = static_cast<std::size_t>(p);
            if (p == l.link.player) continue;
            for (std::uint32_t i = l.chatAck[sp]; i < chat_[sp].size() && ncs < cs.size(); ++i) cs[ncs++] = {p, i + 1, &chat_[sp][i]};
        }
        w.u8(static_cast<std::uint8_t>(ncs));
        for (std::size_t i = 0; i < ncs; ++i) {
            w.u8(static_cast<std::uint8_t>(std::get<0>(cs[i])));
            w.u32(std::get<1>(cs[i]));
            w.str(*std::get<2>(cs[i]));
        }
    }
    return w.data();
}

void NetSession::flush(std::uint64_t now) {
    if (state_ == State::Ended) return;
    if (pauseClock_) {
        pausedAtMs_ = now;
        pauseClock_ = false;
    }
    // A pause with a time limit ends by itself: this peer asks to resume (the first peer whose clock runs out
    // resumes everybody; the game goes on after the same tick everywhere).
    if (paused_ && state_ == State::Running && cfg_.start.pauseMaxSec > 0 && pausedAtMs_ != 0 &&
        now - pausedAtMs_ >= std::uint64_t(cfg_.start.pauseMaxSec) * 1000 &&
        resumeWanted_[static_cast<std::size_t>(cfg_.localPlayer)] < pauseEpoch_) {
        resumeWanted_[static_cast<std::size_t>(cfg_.localPlayer)] = pauseEpoch_;
        newData_ = true;
        if (paused_) {
            paused_ = false;
            events_.push_back({NetEvent::Kind::Resumed, cfg_.localPlayer, "time"});
        }
    }
    evaluateDelay(now);
    // "Waiting for ..." bookkeeping (the next tick lacks someone's batch).
    bool blocked = false;
    if (state_ == State::Running && !paused_)
        for (int p = 0; p < cfg_.start.humanCount() && p < players(); ++p) {
            const auto sp = static_cast<std::size_t>(p);
            if (p != cfg_.localPlayer && humanActive(p) && leftAt_[sp] > executedTick_ && have_[sp] < executedTick_ + 1) blocked = true;
        }
    if (blocked && !waiting_) waitSince_ = now;
    waiting_ = blocked;
    for (LinkState& l : links_) {
        const bool periodic = now - l.lastSent >= kResendMs;
        if (leftAt_[static_cast<std::size_t>(l.link.player)] != kNever && state_ != State::Leaving) {
            // A peer that left: tell it a few more times that we know (then silence).
            if (now - l.lastSent < 200) continue;
        } else if (!newData_ && !l.dirty && !periodic) {
            continue;
        }
        const auto pkt = buildPacket(l, now, periodic);
        t_.send(l.link.peer, pkt);
        l.lastSent = now;
        l.dirty = false;
    }
    newData_ = false;
}

void NetSession::evaluateDelay(std::uint64_t now) {
    if (!cfg_.start.adaptiveDelay || state_ != State::Running || paused_ || delayInFlight_ || !authority()) return;
    if (now - lastDelayEval_ < 500) return;
    lastDelayEval_ = now;
    // Warm-up: the first seconds of a game (loading, the first slow frames) say little about the network.
    const std::uint32_t tps = std::max<std::uint32_t>(1, cfg_.ticksPerSecond);
    if (executedTick_ < cfg_.start.startTick + 3 * tps) return;
    double worstMs = -1;
    int from = -1, to = -1;
    auto consider = [&](int a, int b, double rtt, double jitter) {
        const double ms = linkBudget(rtt, jitter);
        if (rtt >= 0 && ms > worstMs) {
            worstMs = ms;
            from = a;
            to = b;
        }
    };
    for (const LinkState& l : links_) {
        if (leftAt_[static_cast<std::size_t>(l.link.player)] != kNever) continue;
        consider(cfg_.localPlayer, l.link.player, l.srtt, l.rttVar);
        if (l.reportRtt >= 0 && leftAt_[l.reportPeer] == kNever)
            consider(l.link.player, l.reportPeer, l.reportRtt, l.reportJitter);
    }
    if (worstMs < 0) return;
    // An order closed now runs inputDelay + 1 ticks later; its batch must reach every peer before then: half
    // the round trip, twice the jitter and a frame on each side.
    const double msPerTick = 1000.0 / tps;
    const double needMs = worstMs + kDelayMarginMs;
    const auto need = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::ceil(needMs / msPerTick)) + 1, game::kMinInputDelay,
                                                game::kMaxInputDelay);
    std::uint32_t want = delay_;
    if (need > delay_) {
        // Too short: when it holds for two looks (1 s), or at once when the game already stalls waiting for batches.
        lowerSince_ = 0;
        if (raiseSeen_ || (waiting_ && now - waitSince_ > 250)) want = need;
        raiseSeen_ = want == delay_;
    } else if (need + 1 < delay_) {
        // Clearly too long for 2 s: down by half the difference (at least one tick).
        raiseSeen_ = false;
        if (lowerSince_ == 0) lowerSince_ = now;
        else if (now - lowerSince_ >= 2000) {
            want = delay_ - std::max<std::uint32_t>(1, (delay_ - need) / 2);
            lowerSince_ = 0;
        }
    } else {
        lowerSince_ = 0;
        raiseSeen_ = false;
    }
    if (want == delay_) return;
    pendingControls_.push_back({NetControl::SetDelay, static_cast<std::uint8_t>(want),
                                static_cast<std::uint8_t>(from), static_cast<std::uint8_t>(to)});
    delayInFlight_ = true;
}

double NetSession::paceFactor(std::uint64_t now) const {
    if (state_ != State::Running || paused_) {
        paceSmooth_ = 1.0;
        lastPaceMs_ = now;
        return 1.0;
    }
    if (lastPaceMs_ != 0 && now <= lastPaceMs_) return paceSmooth_;
    double slowest = 1e18;
    const double perMs = std::max<std::uint32_t>(1, cfg_.ticksPerSecond) / 1000.0;
    for (const LinkState& l : links_) {
        if (leftAt_[static_cast<std::size_t>(l.link.player)] != kNever || l.theirTickAt == 0) continue;
        const double est = l.theirTick + (double(now - l.theirTickAt) + std::max(0.0, l.srtt) * 0.5) * perMs;
        slowest = std::min(slowest, est);
    }
    if (slowest > 1e17) {
        lastPaceMs_ = now;
        return 1.0;
    }
    const double lead = double(executedTick_) - slowest;  // ticks ahead of the slowest peer
    double target = 1.0;
    if (lead > 1.0) target = std::max(0.85, 1.0 - 0.04 * (lead - 1.0));
    else if (lead < -2.0) target = std::min(1.05, 1.0 + 0.02 * (-lead - 2.0));
    // Buffer: ticks whose batches are all here beyond the one being executed. Running low -> slow down in
    // proportion before the wait starts (2+ buffered: full speed, 0: 60 %), instead of run-dry-and-stop.
    double buffered = 1e9;
    for (int p = 0; p < cfg_.start.humanCount() && p < players(); ++p) {
        if (p == cfg_.localPlayer || !humanActive(p)) continue;
        const auto sp = static_cast<std::size_t>(p);
        if (leftAt_[sp] <= executedTick_) continue;
        buffered = std::min(buffered, double(have_[sp]) - double(executedTick_));
    }
    if (buffered < 1e8 && buffered < 2.0) target = std::min(target, 0.6 + 0.2 * std::clamp(buffered, 0.0, 2.0));
    // Ease towards the target (no steps), quicker down than up, normalized to 60 Hz (16.6667 ms) so
    // convergence speed is independent of render FPS.
    const double dtMs = lastPaceMs_ == 0 ? 16.6667 : std::clamp<double>(double(now - lastPaceMs_), 1.0, 100.0);
    lastPaceMs_ = now;
    const double baseK = target < paceSmooth_ ? 0.25 : 0.08;
    const double k = 1.0 - std::pow(1.0 - baseK, dtMs / 16.6667);
    paceSmooth_ += (target - paceSmooth_) * k;
    return paceSmooth_;
}

int NetSession::rttMs(int player) const {
    if (player == cfg_.localPlayer) return 0;
    for (const LinkState& l : links_)
        if (l.link.player == player) return l.srtt < 0 ? -1 : static_cast<int>(std::lround(l.srtt));
    return -1;
}

std::string NetSession::waitingFor(std::uint64_t now) const {
    if (!waiting_ || state_ != State::Running || now - waitSince_ < cfg_.waitNoticeMs) return {};
    std::string names;
    for (int p : waitingPlayers()) {
        if (!names.empty()) names += ", ";
        names += playerName(p);
    }
    return names;
}

void NetSession::leave(std::uint64_t now) {
    if (state_ == State::Leaving || state_ == State::Ended) return;
    const auto me = static_cast<std::size_t>(cfg_.localPlayer);
    leftAt_[me] = have_[me];  // our last closed batch: the others run up to it, then without us
    state_ = State::Leaving;
    leaveAt_ = now;
    newData_ = true;
}

bool NetSession::leaveDone(std::uint64_t now) const {
    if (state_ != State::Leaving) return true;
    if (now - leaveAt_ > kLeaveLingerMs) return true;
    const auto me = static_cast<std::size_t>(cfg_.localPlayer);
    for (const LinkState& l : links_) {
        if (leftAt_[static_cast<std::size_t>(l.link.player)] != kNever && l.link.player != cfg_.localPlayer) continue;
        if (l.leftEcho[me] == kNever || l.ack[me] < leftAt_[me]) return false;
    }
    return true;
}

void NetSession::sendChat(const std::string& text) {
    if (text.empty() || state_ == State::Ended) return;
    const auto me = static_cast<std::size_t>(cfg_.localPlayer);
    chat_[me].push_back(text.substr(0, 120));
    newData_ = true;
}

void NetSession::sendPing(int px, int py) { sendChat("\x01PING " + std::to_string(px) + " " + std::to_string(py)); }

int NetSession::pausesLeft(int player) const {
    if (player < 0 || player >= players()) return 0;
    if (cfg_.start.unlimitedPauses()) return kUnlimited;
    int pending = 0;
    if (player == cfg_.localPlayer)
        for (const NetControl& c : pendingControls_) pending += c.kind == NetControl::Pause || c.kind == NetControl::PauseRequest;
    return std::max(0, cfg_.start.pausesPerPlayer - pausesUsed_[static_cast<std::size_t>(player)] - pending);
}

bool NetSession::requestPause() {
    if (state_ != State::Running || paused_ || pausesLeft(cfg_.localPlayer) <= 0) return false;
    for (const NetControl& c : pendingControls_)
        if (c.kind == NetControl::Pause || c.kind == NetControl::PauseRequest) return false;  // (already asked)
    const auto epoch = static_cast<std::uint8_t>(pauseEpoch_ & 0xFF);
    bool others = false;
    for (int p = 0; p < players(); ++p)
        if (p != cfg_.localPlayer && humanActive(p) && leftAt_[static_cast<std::size_t>(p)] == kNever) others = true;
    if (cfg_.start.pauseWho == game::PauseWho::Consent && others) {
        if (request_.player >= 0) return false;  // one request at a time
        pendingControls_.push_back({NetControl::PauseRequest, epoch});
    } else {
        pendingControls_.push_back({NetControl::Pause, epoch});
    }
    newData_ = true;
    return true;
}

void NetSession::votePause(bool yes) {
    if (state_ != State::Running || request_.player < 0 || request_.player == cfg_.localPlayer || voted_) return;
    voted_ = true;
    pendingControls_.push_back({NetControl::PauseVote, static_cast<std::uint8_t>((yes ? 0x80 : 0) | request_.player)});
    newData_ = true;
}

std::int64_t NetSession::pauseTimeLeftMs(std::uint64_t now) const {
    if (!paused_ || cfg_.start.pauseMaxSec <= 0) return -1;
    if (pausedAtMs_ == 0) return std::int64_t(cfg_.start.pauseMaxSec) * 1000;
    return std::max<std::int64_t>(0, std::int64_t(cfg_.start.pauseMaxSec) * 1000 - std::int64_t(now - pausedAtMs_));
}

void NetSession::requestResume() {
    if (!paused_) return;
    resumeWanted_[static_cast<std::size_t>(cfg_.localPlayer)] = pauseEpoch_;
    newData_ = true;
    checkResume();
}

void NetSession::checkResume() {
    if (!paused_) return;
    for (int p = 0; p < players(); ++p)
        if (resumeWanted_[static_cast<std::size_t>(p)] >= pauseEpoch_) {
            paused_ = false;
            events_.push_back({NetEvent::Kind::Resumed, p, {}});
            newData_ = true;
            return;
        }
}

void NetSession::surrender() {
    if (state_ != State::Running) return;
    for (const NetControl& c : pendingControls_)
        if (c.kind == NetControl::Surrender) return;
    pendingControls_.push_back({NetControl::Surrender, static_cast<std::uint8_t>(localSide())});
}

void NetSession::sendMovieDone() {
    if (state_ != State::Running) return;
    for (const NetControl& c : pendingControls_)
        if (c.kind == NetControl::MovieDone) return;
    if (movieDone_[static_cast<std::size_t>(cfg_.localPlayer)]) return;
    pendingControls_.push_back({NetControl::MovieDone, 0});
    newData_ = true;
}

bool NetSession::movieDone(int player) const {
    if (player < 0 || player >= players()) return true;
    const auto sp = static_cast<std::size_t>(player);
    return movieDone_[sp] || leftAt_[sp] != kNever || !cfg_.start.players[sp].human;
}

bool NetSession::requestSave() {
    if (state_ != State::Running) return false;
    for (const NetControl& c : pendingControls_)
        if (c.kind == NetControl::Save) return false;
    pendingControls_.push_back({NetControl::Save, 0});
    newData_ = true;
    return true;
}

bool NetSession::drop(int player) {
    if (!authority() || player < 0 || player >= players() || player == cfg_.localPlayer ||
        leftAt_[static_cast<std::size_t>(player)] != kNever)
        return false;
    markLeft(player, dropTick(player), NetEvent::Kind::PlayerDropped, "dropped");
    return true;
}

bool NetSession::authority() const {
    for (int p = 0; p < cfg_.start.humanCount() && p < players(); ++p)
        if (leftAt_[static_cast<std::size_t>(p)] == kNever) return p == cfg_.localPlayer;
    return false;
}

void NetSession::checkTakeovers(const game::World& w) {
    if (!cfg_.start.leaverAi || state_ != State::Running || !authority()) return;
    for (int player = 0; player < cfg_.start.humanCount() && player < players(); ++player) {
        if (!humanActive(player) || leftAt_[static_cast<std::size_t>(player)] == kNever) continue;
        const int side = cfg_.start.sideOf(player);
        if (tookOver_[static_cast<std::size_t>(side)] || !w.isHuman(side)) continue;
        bool partner = false;  // a partner plays the side on
        for (int p = 0; p < cfg_.start.humanCount() && p < players(); ++p)
            if (p != player && humanActive(p) && leftAt_[static_cast<std::size_t>(p)] == kNever && cfg_.start.sideOf(p) == side) partner = true;
        if (partner) continue;
        tookOver_[static_cast<std::size_t>(side)] = true;
        pendingControls_.push_back({NetControl::AiTakeover, static_cast<std::uint8_t>(side)});
        newData_ = true;
    }
}

std::vector<int> NetSession::waitingPlayers() const {
    std::vector<int> out;
    if (!waiting_ || state_ != State::Running) return out;
    for (int p = 0; p < cfg_.start.humanCount() && p < players(); ++p) {
        const auto sp = static_cast<std::size_t>(p);
        if (p == cfg_.localPlayer || !humanActive(p) || leftAt_[sp] <= executedTick_ || have_[sp] >= executedTick_ + 1) continue;
        out.push_back(p);
    }
    return out;
}

std::vector<NetEvent> NetSession::takeEvents() {
    std::vector<NetEvent> out;
    out.swap(events_);
    return out;
}

game::MpStart NetSession::resumeStart() const {
    game::MpStart s = cfg_.start;
    s.startTick = executedTick_;
    s.inputDelay = delay_;
    s.saveHash = 0;
    for (int p = 0; p < players(); ++p) {
        game::MpPlayer& pl = s.players[static_cast<std::size_t>(p)];
        pl.pausesUsed = pausesUsed_[static_cast<std::size_t>(p)];
        pl.absent = pl.human && leftAt_[static_cast<std::size_t>(p)] != kNever;
    }
    return s;
}

game::Replay NetSession::replay() const {
    game::Replay r;
    r.start = cfg_.start;
    r.orders = executed_;
    r.records = records_;
    r.hashes = hashLog_;
    r.endTick = executedTick_;
    r.recordedBy = cfg_.localPlayer;
    return r;
}

// --- desync report -------------------------------------------------------------------------

std::string writeDesyncReport(const DesyncReport& r, const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path folder = fs::path(dir) / ("desync-" + std::to_string(r.tick) + "-p" + std::to_string(r.localPlayer));
    fs::create_directories(folder, ec);
    if (ec) return {};
    auto put = [&](const char* name, const std::vector<std::uint8_t>& b) {
        std::ofstream f(folder / name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
        return bool(f);
    };
    bool ok = put("world.bin", r.world) && put("orders.bin", r.orders) && put("start.bin", r.start);
    {
        std::ofstream f(folder / "info.txt");
        char hash[32];
        std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(r.localHash));
        f << "OpenD2K multiplayer desync report\n"
          << "tick: " << r.tick << "\n"
          << "detail: " << r.detail << "\n"
          << "local player: " << r.localPlayer << "\n"
          << "local sync hash at that tick: " << hash << "\n"
          << "world.bin: saveWorldState at tick " << r.snapshotTick << " (diff with the other player's)\n"
          << "orders.bin: encodeOrders of every order executed so far; start.bin: encodeStart\n";
        ok = ok && bool(f);
    }
    return ok ? folder.string() : std::string();
}

}  // namespace d2k::net
