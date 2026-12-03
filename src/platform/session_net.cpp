// Session parts of a networked game (docs/multiplayer.md Phases B + C): the lockstep's events, the
// chat line, the waiting / paused / desync / left overlays (the Enhanced UI style: Ui panels and the
// TrueType font, in every graphics mode), the host's "drop player" button, stamped pause / resume,
// surrender, co-op partner markers and map pings, and the network Esc menu.

#include "platform/net_game.hpp"
#include "platform/pointer.hpp"
#include "platform/mp_files.hpp"
#include "platform/movies.hpp"
#include "platform/campaign_screens.hpp"
#include "platform/saves.hpp"
#include "platform/session.hpp"
#include "platform/ui.hpp"
#include "render/ui_text.hpp"
#include "render/side_colour.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>

namespace d2k::platform {

namespace {

using render::tr;
using render::trf;

// Players' marker colours (co-op partners share one side colour, so markers go by player).
Colour playerColour(int player) {
    static const Colour k[8] = {{255, 214, 90, 255},  {90, 220, 255, 255},  {255, 120, 220, 255}, {150, 255, 120, 255},
                                {255, 150, 90, 255},  {190, 160, 255, 255}, {255, 255, 255, 255}, {120, 255, 210, 255}};
    return k[player & 7];
}

bool inRect(const SDL_FRect& r, float x, float y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

constexpr Uint64 kMarkerMs = 1600;
constexpr Uint64 kPingMs = 4000;
constexpr Uint64 kDropAfterMs = 15000;

}  // namespace

// Cutscenes: Together, at the end of a co-op mission: this machine plays the victory / defeat movie (when it has
// one), tells the others it is done (a stamped lockstep record), and the result screen waits until every human
// whose game ended is done; a leaver counts as done, and a wait of 10 minutes ends by itself.
void Session::updateEndMovie(net::NetSession& ns) {
    const game::MpStart& st = ns.start();
    if (endMovie_ == EndMovie::Done || !st.campaign() || st.cutscenes != game::CoopCutscenes::Together || !movies_) return;
    const Uint64 now = SDL_GetTicks();
    const game::GameEnd end = myEndState();
    if (endMovie_ == EndMovie::None) {
        if (end == game::GameEnd::None) return;
        static const char* const kHouse[3] = {"atreides", "harkonnen", "ordos"};
        const int house = std::clamp(world_->sides()[static_cast<std::size_t>(playerSide_)].house, 0, 2);
        int h = 0, n = 0;
        std::string name;
        if (end == game::GameEnd::Lost) name = "mve_lost";
        else if (CampaignScreens::parseCampaignMap(st.mission, h, n) && n == 9) name = std::string("mve_") + kHouse[house] + "_wins";  // the last mission's finale
        endMovieSince_ = now;
        endMovie_ = !name.empty() && movies_->available(name, house) && movies_->play(name, house, true) ? EndMovie::Playing : EndMovie::Waiting;
        SDL_Log("Multiplayer: end of the mission, movie %s (%s)", name.empty() ? "-" : name.c_str(), endMovie_ == EndMovie::Playing ? "playing" : "none here");
    }
    if (endMovie_ == EndMovie::Playing && !movies_->active()) {
        endMovie_ = EndMovie::Waiting;
        endMovieSince_ = now;
    }
    if (endMovie_ != EndMovie::Waiting) return;
    if (!endMovieSent_) {
        endMovieSent_ = true;
        ns.sendMovieDone();
    }
    // Everybody whose game has ended must be done; a player still fighting does not hold the others.
    bool all = true;
    for (int p = 0; p < st.humanCount(); ++p) {
        if (ns.movieDone(p) || world_->gameEndState(st.sideOf(p)) == game::GameEnd::None) continue;
        all = false;
    }
    if (all || ns.state() != net::NetSession::State::Running || now - endMovieSince_ > 10 * 60 * 1000) endMovie_ = EndMovie::Done;
}

void Session::drawEndWaiting(Ui& ui) {
    Ui::ModernScope modern(ui);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    const float s = ui.textScale;
    const std::string msg = render::tr("Waiting for your partner...");
    const float w = ui.textWidth(msg, s) + 40, h = ui.textHeight(s) + 18;
    const SDL_FRect box{viewW_ / 2.0f - w / 2, viewH_ / 3.0f + 31 * 3 + 30, w, h};
    ui.panel(box);
    ui.text(msg, box.x + w / 2, box.y + 9, Colour{255, 226, 170, 255}, s, Align::Centre);
    ui.takeBack();
    ui.takeActivate();
}

void Session::netEvents() {
    if (!net_ || !net_->session) return;
    net::NetSession& ns = *net_->session;
    const Uint64 now = SDL_GetTicks();
    for (const net::NetEvent& e : ns.takeEvents()) {
        switch (e.kind) {
        case net::NetEvent::Kind::Chat: netNotices_.push_back({ns.playerName(e.player) + ": " + e.text, now + 12000}); break;
        case net::NetEvent::Kind::PlayerLeft:
        case net::NetEvent::Kind::PlayerDropped: {
            std::string t = trf(e.kind == net::NetEvent::Kind::PlayerLeft ? "%s left the game" : "%s was disconnected", ns.playerName(e.player).c_str());
            if (!e.text.empty()) t += " (" + e.text + ")";
            // What happens to the side: a partner plays on, the computer takes over (a stamped record follows), or it idles.
            const int side = ns.start().sideOf(e.player);
            bool partner = false;
            for (int p = 0; p < ns.start().humanCount(); ++p)
                if (p != e.player && !ns.leftGame(p) && ns.start().sideOf(p) == side) partner = true;
            const bool mine = side == playerSide_;
            t += " - " + std::string(partner ? (mine ? tr("you keep commanding your shared side") : tr("their partner keeps commanding the side"))
                                             : ns.start().leaverAi ? tr("the computer takes over the side") : tr("the side stays, idle"));
            netNotices_.push_back({t, now + 15000});
            SDL_Log("Multiplayer: %s", t.c_str());
            break;
        }
        case net::NetEvent::Kind::Desync: {
            std::string where;
            if (const net::DesyncReport* r = ns.desync()) {
                const std::string dir = net::writeDesyncReport(*r, net_->reportDir);
                where = dir.empty() ? std::string(" ") + tr("(the report could not be written)") : std::string(" ") + trf("Report: %s", dir.c_str());
                SDL_Log("Multiplayer: DESYNC %s%s", e.text.c_str(), where.c_str());
            }
            netBanner_ = std::string(tr("The game stopped: the simulations differ.")) + " (" + e.text + ")" + where;
            break;
        }
        case net::NetEvent::Kind::MovieDone:
            SDL_Log("Multiplayer: %s finished the end movie (tick %d)", ns.playerName(e.player).c_str(), e.x);
            break;
        case net::NetEvent::Kind::Ended:
            netBanner_ = trf("Game over: %s", e.text.c_str());
            SDL_Log("Multiplayer: %s", e.text.c_str());
            break;
        case net::NetEvent::Kind::Paused:
            netNotices_.push_back({trf("%s paused the game", ns.playerName(e.player).c_str()), now + 6000});
            SDL_Log("Multiplayer: paused by %s after tick %d", ns.playerName(e.player).c_str(), e.x);
            break;
        case net::NetEvent::Kind::Resumed:
            netNotices_.push_back({e.text == "time" ? std::string(tr("The pause reached its time limit")) : trf("%s resumed the game", ns.playerName(e.player).c_str()),
                                   now + 6000});
            SDL_Log("Multiplayer: resumed by %s at tick %u%s", ns.playerName(e.player).c_str(), world_->gameTicks(), e.text == "time" ? " (time limit)" : "");
            break;
        case net::NetEvent::Kind::DelayChanged:
            // No on-screen notice: the delay is debug information (Tab overlay only).
            SDL_Log("Multiplayer: input delay %d ticks from tick %d", e.x, e.y);
            break;
        case net::NetEvent::Kind::PauseRequested:
            netNotices_.push_back({e.player == ns.localPlayer() ? std::string(tr("Pause requested - the other players must accept"))
                                                                 : trf("%s asks for a pause", ns.playerName(e.player).c_str()),
                                   now + 6000});
            SDL_Log("Multiplayer: %s asks for a pause (tick %d)", ns.playerName(e.player).c_str(), e.x);
            break;
        case net::NetEvent::Kind::PauseDeclined:
            netNotices_.push_back({e.player < 0 ? std::string(tr("Nobody answered the pause request in time"))
                                                : trf("%s declined the pause", ns.playerName(e.player).c_str()),
                                   now + 6000});
            SDL_Log("Multiplayer: the pause request of %s was declined (tick %d)", ns.playerName(e.side).c_str(), e.x);
            break;
        case net::NetEvent::Kind::SaveGame: writeNetSave(e.player); break;
        case net::NetEvent::Kind::Surrendered:
            netNotices_.push_back({trf("%s surrendered", ns.playerName(e.player).c_str()), now + 12000});
            break;
        case net::NetEvent::Kind::AiTakeover:
            netNotices_.push_back({tr("The computer player takes over the leaver's side"), now + 10000});
            SDL_Log("Multiplayer: AI takeover of side %d at tick %u", e.side, world_->gameTicks());
            break;
        case net::NetEvent::Kind::Ping:
            netPings_.push_back({float(e.x), float(e.y), e.player, now});
            netNotices_.push_back({trf("%s pinged the map", ns.playerName(e.player).c_str()), now + 5000});
            break;
        }
    }
    netNotices_.erase(std::remove_if(netNotices_.begin(), netNotices_.end(), [&](const NetNotice& n) { return n.until < now; }),
                      netNotices_.end());
    while (netNotices_.size() > 8) netNotices_.erase(netNotices_.begin());
    netPings_.erase(std::remove_if(netPings_.begin(), netPings_.end(), [&](const NetPing& p) { return now - p.since > kPingMs; }), netPings_.end());
    netMarkers_.erase(std::remove_if(netMarkers_.begin(), netMarkers_.end(), [&](const NetMarker& m) { return m.until < now; }),
                      netMarkers_.end());
}

// After each networked tick: the units a co-op partner (another player on this side or an allied
// side) just ordered get a marker with that player's colour and name for a moment.
void Session::netRecordOrders() {
    if (!net_ || !net_->session) return;
    const net::NetSession& ns = *net_->session;
    const Uint64 until = SDL_GetTicks() + kMarkerMs;
    for (const game::StampedOrder& o : ns.lastTickOrders()) {
        if (o.player == ns.localPlayer()) continue;
        const int side = o.side;
        if (side != playerSide_ && world_->diplomacy(playerSide_, side) != 0) continue;
        switch (o.order.kind) {
        case game::World::Order::AppendMove:
        case game::World::Order::Move:
        case game::World::Order::Stop:
        case game::World::Order::AttackUnit:
        case game::World::Order::AttackBuilding:
        case game::World::Order::AttackTile:
        case game::World::Order::Guard:
        case game::World::Order::Retreat:
        case game::World::Order::Deploy:
        case game::World::Order::DockRefinery:
        case game::World::Order::RepairUnit:
        case game::World::Order::AttackMove: break;
        default: continue;
        }
        if (!world_->unit(side, o.order.unitIndex)) continue;
        bool found = false;
        for (NetMarker& m : netMarkers_)
            if (m.side == side && m.unit == o.order.unitIndex) {
                m.player = o.player;
                m.until = until;
                found = true;
            }
        if (!found && netMarkers_.size() < 200) netMarkers_.push_back({side, o.order.unitIndex, o.player, until});
    }
}

void Session::drawNetMarkers(Ui& ui, const std::function<bool(float, float, float&, float&)>& toScreen, float zoom) {
    if (!net_ || !net_->session || (netMarkers_.empty() && netPings_.empty())) return;
    const net::NetSession& ns = *net_->session;
    Ui::ModernScope modern(ui, true);
    const Uint64 now = SDL_GetTicks();
    const float s = std::max(1.0f, Ui::bodyScaleFor(outW_, outH_));
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
    // Partner markers: a coloured bracket over the unit and the partner's name (the names once per group).
    std::vector<std::pair<float, float>> labelled;
    for (const NetMarker& m : netMarkers_) {
        const game::Unit* u = world_->unit(m.side, m.unit);
        if (!u) continue;
        float sx = 0, sy = 0;
        if (!toScreen(u->posX / 65536.0f, u->posY / 65536.0f, sx, sy)) continue;
        const float fade = std::clamp(float(m.until - std::min(m.until, now)) / 400.0f, 0.0f, 1.0f);
        Colour c = playerColour(m.player);
        c.a = static_cast<Uint8>(230 * fade);
        const float r = 13 * zoom;
        const float len = 5 * zoom;
        SDL_SetRenderDrawColor(r_, c.r, c.g, c.b, c.a);
        for (int k = 0; k < 2; ++k) {  // two-pixel corner brackets
            const float o = float(k);
            SDL_RenderLine(r_, sx - r - o, sy - r - o, sx - r + len, sy - r - o);
            SDL_RenderLine(r_, sx - r - o, sy - r - o, sx - r - o, sy - r + len);
            SDL_RenderLine(r_, sx + r + o, sy - r - o, sx + r - len, sy - r - o);
            SDL_RenderLine(r_, sx + r + o, sy - r - o, sx + r + o, sy - r + len);
            SDL_RenderLine(r_, sx - r - o, sy + r + o, sx - r + len, sy + r + o);
            SDL_RenderLine(r_, sx - r - o, sy + r + o, sx - r - o, sy + r - len);
            SDL_RenderLine(r_, sx + r + o, sy + r + o, sx + r - len, sy + r + o);
            SDL_RenderLine(r_, sx + r + o, sy + r + o, sx + r + o, sy + r - len);
        }
        bool near = false;
        for (const auto& [lx, ly] : labelled)
            if (std::fabs(lx - sx) < 60 * s && std::fabs(ly - sy) < 24 * s) near = true;
        if (!near) {
            labelled.emplace_back(sx, sy);
            ui.text(ns.playerName(m.player), sx, sy - r - ui.textHeight(s) - 2 * s, c, s, Align::Centre);
        }
    }
    // Pings: rings growing out of the point, the pinger's name.
    for (const NetPing& p : netPings_) {
        float sx = 0, sy = 0;
        if (!toScreen(p.x, p.y, sx, sy)) continue;
        const float t = float(now - p.since) / 1000.0f;
        Colour c = playerColour(p.player);
        for (int ring = 0; ring < 3; ++ring) {
            const float phase = std::fmod(t + ring * 0.33f, 1.0f);
            const float rad = (6 + 34 * phase) * std::max(0.6f, zoom);
            c.a = static_cast<Uint8>(220 * (1 - phase) * std::clamp((float(kPingMs) / 1000.0f - t) / 1.0f, 0.0f, 1.0f));
            SDL_SetRenderDrawColor(r_, c.r, c.g, c.b, c.a);
            constexpr int kSeg = 40;
            for (float rr : {rad, rad + 1.0f})
                for (int i = 0; i < kSeg; ++i) {
                    const float a0 = 6.2831853f * i / kSeg, a1 = 6.2831853f * (i + 1) / kSeg;
                    SDL_RenderLine(r_, sx + rr * std::cos(a0), sy + rr * std::sin(a0), sx + rr * std::cos(a1), sy + rr * std::sin(a1));
                }
        }
        c.a = static_cast<Uint8>(255 * std::clamp(float(kPingMs) / 1000.0f - t, 0.0f, 1.0f));
        const SDL_FRect dot{sx - 3 * s, sy - 3 * s, 6 * s, 6 * s};
        SDL_SetRenderDrawColor(r_, c.r, c.g, c.b, c.a);
        SDL_RenderFillRect(r_, &dot);
        ui.text(ns.playerName(p.player), sx, sy - 44 * std::max(0.6f, zoom) - ui.textHeight(s), c, s, Align::Centre);
    }
}

bool Session::netPausedHard() const {
    return net_ && net_->session && net_->session->paused() && !net_->session->start().ordersWhilePaused();
}

void Session::netTogglePause() {
    if (!net_ || !net_->session) return;
    net::NetSession& ns = *net_->session;
    const Uint64 now = SDL_GetTicks();
    if (ns.paused()) {
        ns.requestResume();
    } else if (ns.state() == net::NetSession::State::Running) {
        if (ns.requestPause()) netNotices_.push_back({tr("Pause requested"), now + 3000});
        else if (ns.pauseRequester() >= 0) netNotices_.push_back({tr("A pause request is already open"), now + 4000});
        else netNotices_.push_back({ns.start().pausesPerPlayer != 0 ? tr("No pauses left") : tr("Pausing is off in this game"), now + 4000});
    }
}

bool Session::handleNetClick(const SDL_Event& e) {
    if (!net_ || !net_->session) return false;
    net::NetSession& ns = *net_->session;
    if (e.type != SDL_EVENT_MOUSE_BUTTON_DOWN || e.button.button != SDL_BUTTON_LEFT) return false;
    const float x = e.button.x, y = e.button.y;
    for (const NetButton& b : netButtons_) {
        if (!inRect(b.r, x, y)) continue;
        if (b.action == 1) ns.drop(b.player);
        else if (b.action == 2) ns.requestResume();
        else if (b.action == 3) netTogglePause();
        else if (b.action == 4 || b.action == 5) ns.votePause(b.action == 4);
        return true;
    }
    // Alt+click on the battlefield with nothing of ours selected (no unit, no building): a map ping for everybody.
    if (paused_ || classicUi() || !(SDL_GetModState() & SDL_KMOD_ALT) || x >= viewW_ || y < 0 || y >= viewH_) return false;
    const game::Side& me = world_->sides()[static_cast<std::size_t>(playerSide_)];
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
        if (me.units[static_cast<std::size_t>(i)].selected) return false;  // (Alt+click with units: the original's force move)
    for (int i = me.firstBuilding; i != -1; i = me.nextObject(i))
        if (me.buildings[static_cast<std::size_t>(i)].selected) return false;  // (Alt+click with a factory selected: its rally point)
    float wx = 0, wy = 0;
    screenToWorld(x, y, wx, wy, false);
    ns.sendPing(static_cast<int>(wx), static_cast<int>(wy));
    netPings_.push_back({wx, wy, ns.localPlayer(), SDL_GetTicks()});
    return true;
}

bool Session::handleChatEvent(const SDL_Event& e) {
    SDL_Window* win = SDL_GetRenderWindow(r_);
    if (chatOpen_) {
        if (e.type == SDL_EVENT_TEXT_INPUT) {
            if (chatText_.size() < 100) chatText_ += e.text.text;
            return true;
        }
        if (e.type == SDL_EVENT_KEY_DOWN) {
            if (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) {
                if (!chatText_.empty() && net_->session) {
                    net_->session->sendChat(chatText_);
                    netNotices_.push_back({net_->session->playerName(net_->session->localPlayer()) + ": " + chatText_, SDL_GetTicks() + 12000});
                }
                chatText_.clear();
                chatOpen_ = false;
                if (win) SDL_StopTextInput(win);
            } else if (e.key.key == SDLK_ESCAPE) {
                chatText_.clear();
                chatOpen_ = false;
                if (win) SDL_StopTextInput(win);
            } else if (e.key.key == SDLK_BACKSPACE && !chatText_.empty()) {
                // (UTF-8: drop the whole last character)
                std::size_t n = chatText_.size() - 1;
                while (n > 0 && (static_cast<unsigned char>(chatText_[n]) & 0xC0) == 0x80) --n;
                chatText_.resize(n);
            }
            return true;
        }
        return e.type == SDL_EVENT_KEY_UP;
    }
    if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) && !paused_ &&
        !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT)) && net_->session &&
        net_->session->state() == net::NetSession::State::Running) {
        chatOpen_ = true;
        chatText_.clear();
        if (win) SDL_StartTextInput(win);
        return true;
    }
    return false;
}

// The overlays over the game, in output pixels: a banner panel at the top (desync / game over /
// paused / waiting, with the host's Drop buttons after 15 s), the notices and the chat line at the
// bottom left. Buttons are remembered for handleNetClick (the game's clicks do not reach the Ui).
void Session::drawNetOverlay(Ui& ui) {
    netButtons_.clear();
    if (!net_ || !net_->session) return;
    static const bool boardShot = std::getenv("D2K_MP_BOARD") != nullptr;  // (screenshots: Tab held)
    if (boardShot) netBoard_ = true;
    net::NetSession& ns = *net_->session;
    SDL_Rect vp{}, clip{};
    SDL_GetRenderViewport(r_, &vp);
    const bool clipped = SDL_RenderClipEnabled(r_);
    if (clipped) SDL_GetRenderClipRect(r_, &clip);
    float rsx = 1, rsy = 1;
    SDL_GetRenderScale(r_, &rsx, &rsy);
    SDL_SetRenderViewport(r_, nullptr);
    SDL_SetRenderClipRect(r_, nullptr);
    SDL_SetRenderScale(r_, 1, 1);
    int ow = 0, oh = 0;
    d2k::platform::currentRenderOutputSize(r_, &ow, &oh);
    Ui::ModernScope modern(ui, true);
    const float oldScale = ui.textScale;
    const float s = std::max(1.0f, Ui::bodyScaleFor(ow, oh));
    ui.textScale = Ui::labelScaleFor(ow, oh);
    const float ls = ui.textScale;
    const Uint64 now = SDL_GetTicks();
    const float W = float(ow);
    // --- the banner ---
    std::string head, body;
    bool bad = false;
    std::vector<int> waiting;
    if (!netBanner_.empty()) {
        bad = true;
        head = ns.state() == net::NetSession::State::Desync ? tr("DESYNC") : tr("GAME OVER");
        body = netBanner_ + "  " + tr("Esc: menu");
    } else if (ns.paused()) {
        head = trf("Paused by %s", ns.playerName(ns.pausedBy()).c_str());
        const int left = ns.pausesLeft(ns.localPlayer());
        body = left >= net::NetSession::kUnlimited ? std::string(tr("Pauses left: unlimited.")) : trf("Pauses left: %d.", left);
        if (const std::int64_t ms = ns.pauseTimeLeftMs(now); ms >= 0)
            body += " " + trf("The game goes on by itself in %d:%02d.", int(ms / 60000), int(ms / 1000 % 60));
        body += std::string(" ") + tr("Space or Resume continues for everybody.");
        if (ns.start().ordersWhilePaused()) body += std::string(" ") + tr("Tactical pause: you can give orders; they run when the game goes on.");
    } else if (ns.pauseRequester() >= 0 && ns.state() == net::NetSession::State::Running) {
        head = trf("%s asks for a pause", ns.playerName(ns.pauseRequester()).c_str());
        body = ns.pauseRequester() == ns.localPlayer() ? std::string(tr("Waiting for the other players to accept..."))
               : ns.pauseVoted()                       ? std::string(tr("You answered. Waiting for the others..."))
                                                       : std::string(tr("Every player must accept. No answer in 20 s declines it."));
    } else if (!(waiting = ns.waitingPlayers()).empty() && ns.waitingMs(now) >= 1000) {
        std::string names;
        for (int p : waiting) names += (names.empty() ? "" : ", ") + ns.playerName(p);
        head = trf("Waiting for %s...", names.c_str());
        const Uint64 ms = ns.waitingMs(now);
        body = trf("%u s", unsigned(ms / 1000));
        if (ns.authority() && ms < kDropAfterMs) body += "  -  " + trf("you can drop a player after %u s", unsigned(kDropAfterMs / 1000));
    }
    if (!head.empty()) {
        const float bw = std::min(W - 32 * s, 560 * s), pad = 12 * s;
        const float headH = ui.textHeight(ls + 1);
        const float bodyH = ui.wrapped(body, {0, 0, bw - 2 * pad, 10000}, theme::kText, s, 0, false);
        const bool voting = !ns.paused() && ns.pauseRequester() >= 0 && !ns.pauseVoted() && netBanner_.empty();
        const bool buttons = (ns.paused() && netBanner_.empty()) || voting || (!waiting.empty() && ns.authority() && ns.waitingMs(now) >= kDropAfterMs);
        const float btnH = 26 * s;
        const float bh = pad + headH + 6 * s + bodyH + (buttons ? 8 * s + btnH : 0) + pad;
        const SDL_FRect box{std::round((W - bw) / 2), std::round(oh * 0.12f), bw, bh};
        ui.panel(box);
        ui.outline(box, bad ? theme::kBad : theme::kAccent, 1);
        ui.text(head, box.x + bw / 2, box.y + pad, bad ? theme::kBad : theme::kTitle, ls + 1, Align::Centre);
        ui.wrapped(body, {box.x + pad, box.y + pad + headH + 6 * s, bw - 2 * pad, bodyH + 4}, theme::kText, s);
        if (buttons) {
            float bx = box.x + pad;
            const float by = box.y + bh - pad - btnH;
            auto button = [&](const std::string& label, int action, int player, ButtonStyle st) {
                const float w = std::min(220 * s, ui.textWidth(label, ls) + 30 * s);
                const SDL_FRect r{bx, by, w, btnH};
                ui.button(r, label, st);  // drawn by the Ui; the click arrives through handleNetClick
                netButtons_.push_back({r, action, player});
                bx += w + 8 * s;
            };
            if (ns.paused()) button(tr("Resume"), 2, -1, ButtonStyle::Primary);
            else if (voting) {
                button(tr("Accept"), 4, -1, ButtonStyle::Primary);
                button(tr("Decline"), 5, -1, ButtonStyle::Normal);
            } else
                for (int p : waiting) button(trf("Drop %s", ns.playerName(p).c_str()), 1, p, ButtonStyle::Normal);
        }
    }
    // --- notices + chat, bottom left ---
    {
        float y = oh * 0.60f;
        const float lineH = ui.textHeight(s) + 6 * s;
        const float maxW = std::min(W * 0.55f, 640 * s);
        for (const NetNotice& n : netNotices_) {
            const std::string t = ui.ellipsize(n.text, maxW - 16 * s, s);
            const SDL_FRect r{12 * s, y, ui.textWidth(t, s) + 16 * s, lineH};
            ui.fill(r, Colour{20, 13, 8, 190});
            ui.fill({r.x, r.y, 3 * s, r.h}, theme::kAccent);
            ui.text(t, r.x + 9 * s, r.y + 3 * s, Colour{255, 232, 180, 255}, s);
            y += lineH + 3 * s;
        }
        if (chatOpen_) {
            const std::string t = std::string(tr("Say:")) + " " + chatText_ + ((now / 500) % 2 ? "_" : " ");
            const SDL_FRect r{12 * s, y + 4 * s, maxW, lineH + 4 * s};
            ui.panel(r);
            ui.outline(r, theme::kAccent, 1);
            ui.text(ui.ellipsize(t, maxW - 16 * s, s), r.x + 8 * s, r.y + 5 * s, theme::kText, s);
        }
    }
    ui.textScale = oldScale;
    SDL_SetRenderScale(r_, rsx, rsy);
    SDL_SetRenderViewport(r_, &vp);
    if (clipped) SDL_SetRenderClipRect(r_, &clip);
}

// The Esc menu of a network game: the game runs on behind it. Pause (stamped, limited), surrender
// (asks twice), leave.
void Session::drawNetPauseMenu(Ui& ui) {
    net::NetSession& ns = *net_->session;
    const float s = Ui::bodyScaleFor(outW_, outH_);
    ui.textScale = Ui::labelScaleFor(outW_, outH_);
    const float gap = 10 * s, w = 380 * s, bh = 40 * s;
    const int rows = 7;
    const float top = 104 * s;
    const float h = top + rows * bh + (rows - 1) * gap + 24 * s;
    const SDL_FRect box{std::round(outW_ / 2.0f - w / 2), std::round(outH_ / 2.0f - h / 2), w, h};
    ui.panel(box);
    const float ts = ui.textScale + 1;
    ui.text(tr("MENU"), box.x + w / 2, box.y + 16 * s, theme::kTitle, ts, Align::Centre);
    const std::string sub = ns.paused() ? trf("Paused by %s", ns.playerName(ns.pausedBy()).c_str()) : std::string(tr("The game goes on for everybody"));
    ui.text(ui.ellipsize(sub, w - 30 * s, s), box.x + w / 2, box.y + 20 * s + ui.textHeight(ts) + 6 * s, theme::kDim, s, Align::Centre);
    auto row = [&](int i) { return SDL_FRect{box.x + 24 * s, box.y + top + i * (bh + gap), w - 48 * s, bh}; };
    const bool running = ns.state() == net::NetSession::State::Running;
    const bool playing = running && myEndState() == game::GameEnd::None;
    if (ui.takeBack()) { setPaused(false); return; }
    if (ui.button(row(0), tr("Return to the game"), ButtonStyle::Primary)) setPaused(false);
    if (ui.button(row(1), tr("Options"))) { pauseOptions_ = true; ui.resetFocus(0); }
    if (ns.paused()) {
        if (ui.button(row(2), tr("Resume for everybody"), ButtonStyle::Normal, running)) ns.requestResume();
    } else {
        const int left = ns.pausesLeft(ns.localPlayer());
        const std::string label = left >= net::NetSession::kUnlimited ? std::string(tr("Pause the game")) : trf("Pause the game (%d left)", left);
        if (ui.button(row(2), label, ButtonStyle::Normal, running && left > 0)) {
            netTogglePause();
            setPaused(false);
        }
    }
    const Uint64 now = SDL_GetTicks();
    const bool armed = surrenderArmed_ && now - surrenderArmed_ < 3000;
    if (ui.button(row(3), armed ? tr("Really surrender?") : tr("Surrender"), armed ? ButtonStyle::Primary : ButtonStyle::Normal, playing)) {
        if (armed) {
            ns.surrender();
            surrenderArmed_ = 0;
            setPaused(false);
        } else {
            surrenderArmed_ = now;
        }
    }
    // A save every peer writes after the same tick (saves/mp); the lobby resumes it with the same players.
    if (ui.button(row(4), tr("Save the game (everybody)"), ButtonStyle::Normal, playing)) {
        if (ns.requestSave()) netNotices_.push_back({tr("Save requested"), now + 3000});
        setPaused(false);
    }
    if (ui.button(row(5), tr("Leave the game"))) result_ = SessionResult::QuitToMenu;
    if (ui.button(row(6), tr("Quit game"))) result_ = SessionResult::QuitApp;
}

// A stamped save (NetEvent::SaveGame): every peer writes the same file after the same tick, before the next tick
// runs (NetSession holds the ticks until saveDone).
void Session::writeNetSave(int asker) {
    if (!net_ || !net_->session) return;
    net::NetSession& ns = *net_->session;
    game::SaveMeta m = saveMetaOf(data_->start, playerSide_);
    m.name = std::string(tr("Multiplayer")) + " - " + data_->start.title;
    m.savedAt = static_cast<std::int64_t>(std::time(nullptr));
    m.cameraX = cam_.x;
    m.cameraY = cam_.y;
    m.cameraZoom = cam_.zoom / ppp_;
    m.gameTicks = world_->gameTicks();
    std::string err;
    const std::string path = writeMpSave(ns.resumeStart(), game::writeSaveFile(m, *world_), err);
    ns.saveDone();
    const Uint64 now = SDL_GetTicks();
    if (path.empty()) {
        netNotices_.push_back({trf("The game could not be saved: %s", err.c_str()), now + 8000});
        SDL_Log("Multiplayer: save failed: %s", err.c_str());
        return;
    }
    netNotices_.push_back({trf("Game saved (asked by %s): %s", ns.playerName(asker).c_str(), std::filesystem::path(path).filename().string().c_str()),
                           now + 8000});
    mentatSpeech("GAMESAVED", true);
    SDL_Log("Multiplayer: saved after tick %u (asked by %s): %s", world_->gameTicks(), ns.playerName(asker).c_str(), path.c_str());
}

// The replay of a network game, written when the session ends (replays/ in the user data folder; a real game
// only, not the one-frame runs).
void Session::writeNetReplay() {
    if (!net_ || !net_->session || !world_ || !cfg_.liveTiming) return;
    const net::NetSession& ns = *net_->session;
    if (world_->gameTicks() <= ns.start().startTick) return;
    game::Replay r = ns.replay();
    if (r.endTick == world_->gameTicks()) r.endHash = game::worldSyncHash(*world_);
    r.startWorld = netStartWorld_;
    r.startWorldVersion = netStartWorldVersion_;
    r.title = data_->start.title;
    r.savedAt = static_cast<std::int64_t>(std::time(nullptr));
    std::string err;
    const std::string path = writeReplayFile(r, err);
    SDL_Log("Multiplayer: replay %s", path.empty() ? ("not written: " + err).c_str() : path.c_str());
}

// Tab in a network game: every player with the side, the state, the round trip to this machine and the pauses
// left; the input delay and this machine's pace.
void Session::drawNetBoard(Ui& ui) {
    if (!net_ || !net_->session) return;
    const net::NetSession& ns = *net_->session;
    const game::MpStart& st = ns.start();
    Ui::ModernScope modern(ui, true);
    const float s = std::max(1.0f, Ui::bodyScaleFor(outW_, outH_));
    const float oldScale = ui.textScale;
    ui.textScale = s;
    const float lineH = ui.textHeight(s) + 7 * s, pad = 12 * s;
    std::vector<int> rows;
    for (int p = 0; p < static_cast<int>(st.players.size()); ++p) rows.push_back(p);
    const float w = std::min(float(outW_) - 32 * s, 560 * s);
    const float h = pad * 2 + lineH * (rows.size() + 5) + 4 * s;
    const SDL_FRect box{std::round((outW_ - w) / 2), std::max(0.f, std::min(std::round(outH_ * 0.40f), outH_ - h)), w, h};
    ui.panel(box);
    ui.outline(box, theme::kAccent, 1);
    float y = box.y + pad;
    const Uint64 now = SDL_GetTicks();
    const int tps = std::max(1, ruleTicksPerSecond());
    ui.text(tr("Players"), box.x + pad, y, theme::kTitle, s + 1);
    const std::string info = trf("Input delay %u ticks (%u ms)%s", ns.inputDelay(), ns.inputDelay() * 1000u / unsigned(tps),
                                 st.adaptiveDelay ? (std::string(" - ") + tr("adaptive")).c_str() : "") +
                             (std::abs(ns.paceFactor(now) - 1.0) > 0.005 ? "  " + trf("pace %d%%", int(std::lround(ns.paceFactor(now) * 100))) : std::string());
    ui.text(ui.ellipsize(info, w * 0.6f, s), box.x + w - pad, y + 2 * s, theme::kDim, s, Align::Right);
    y += lineH + 4 * s;
    const auto [from, to] = ns.lastDelayRiseLink();
    const double waitSec = (netWaitTotalNs_ + (netWaitSinceNs_ ? SDL_GetTicksNS() - netWaitSinceNs_ : 0)) / 1e9;
    const std::string cause = std::string(tr("Last delay increase")) + ": " +
                              (from >= 0 ? ns.playerName(from) + " / " + ns.playerName(to) : "-");
    ui.text(ui.ellipsize(cause, w - pad * 2, s), box.x + pad, y, theme::kDim, s);
    y += lineH;
    ui.text(trf("Time waiting for orders: %.2f s", waitSec), box.x + pad, y, theme::kDim, s);
    y += lineH;
    ui.text(trf("Sync hash: %.2f ms   Snapshot: %.2f ms", ns.lastHashMs(), ns.lastSnapshotMs()), box.x + pad, y, theme::kDim, s);
    y += lineH;
    const float cName = box.x + pad, cSide = box.x + w * 0.38f, cState = box.x + w * 0.52f, cPing = box.x + w * 0.74f, cPause = box.x + w - pad;
    ui.text(tr("Player"), cName, y, theme::kDim, s);
    ui.text(tr("Side"), cSide, y, theme::kDim, s);
    ui.text(tr("State"), cState, y, theme::kDim, s);
    ui.text(tr("Ping"), cPing, y, theme::kDim, s);
    ui.text(tr("Pauses"), cPause, y, theme::kDim, s, Align::Right);
    y += lineH;
    for (int p : rows) {
        const game::MpPlayer& pl = st.players[static_cast<std::size_t>(p)];
        const bool me = pl.human && p == ns.localPlayer();
        if (me) ui.fill({box.x + 4 * s, y - 2 * s, w - 8 * s, lineH}, Colour{255, 200, 120, 26});
        const int side = st.sideOf(p);
        const auto base = render::sideBaseColour(*world_, side, data_->colours);
        const Colour armyColour{Uint8(base), Uint8(base >> 8), Uint8(base >> 16), 255};
        ui.text(ui.ellipsize(pl.name, cSide - cName - 6 * s, s), cName, y, armyColour, s);
        ui.text(std::to_string(side + 1), cSide, y, theme::kText, s);
        std::string state;
        if (!pl.human) state = tr("Computer");
        else if (ns.leftGame(p)) state = st.leaverAi ? tr("Left (computer)") : tr("Left");
        else if (me) state = tr("You");
        else state = tr("Playing");
        ui.text(state, cState, y, theme::kText, s);
        if (pl.human && !me && !ns.leftGame(p)) {
            const int rtt = ns.rttMs(p);
            const Colour c = rtt < 0 ? theme::kDim : rtt < 80 ? Colour{140, 220, 120, 255} : rtt < 200 ? Colour{230, 200, 90, 255} : theme::kBad;
            ui.text(rtt < 0 ? std::string("-") : trf("%d ms", rtt), cPing, y, c, s);
        }
        if (pl.human) {
            const int left = ns.pausesLeft(p);
            ui.text(left >= net::NetSession::kUnlimited ? std::string("-") : std::to_string(left), cPause, y, theme::kText, s, Align::Right);
        }
        y += lineH;
    }
    ui.textScale = oldScale;
}

}  // namespace d2k::platform
