// In-lobby transfer of community content (net/file_transfer.hpp, docs/multiplayer.md section 14).

#include "net/file_transfer.hpp"

#include "formats/compress.hpp"

#include <algorithm>
#include <cmath>

namespace d2k::net {

using game::SaveError;
using game::SaveReader;
using game::SaveWriter;

namespace {

constexpr std::uint64_t kRequestEveryMs = 500;
constexpr std::uint64_t kAckKeepAliveMs = 300;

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
std::string limited(SaveReader& r, std::size_t n) {
    std::string s = r.str();
    if (s.size() > n) throw SaveError("transfer: string too long");
    return s;
}

// A stream's bytes as one zlib-or-stored block: u32 raw size, u8 method (0 stored, 1 zlib), the data.
std::vector<std::uint8_t> packBlock(const std::vector<std::uint8_t>& raw) {
    std::vector<std::uint8_t> z;
    const bool packed = formats::deflateZlib(raw.data(), raw.size(), z);
    SaveWriter w;
    w.u32(static_cast<std::uint32_t>(raw.size()));
    w.u8(packed ? 1 : 0);
    const auto& d = packed ? z : raw;
    w.bytes(d.data(), d.size());
    return std::move(w.data());
}
bool unpackBlock(const std::vector<std::uint8_t>& in, std::size_t maxRaw, std::vector<std::uint8_t>& out) {
    if (in.size() < 5) return false;
    const std::uint32_t raw = in[0] | (in[1] << 8) | (in[2] << 16) | (std::uint32_t(in[3]) << 24);
    if (raw > maxRaw) return false;
    if (in[4] == 0) {
        if (in.size() - 5 != raw) return false;
        out.assign(in.begin() + 5, in.end());
        return true;
    }
    return in[4] == 1 && formats::inflateZlib(in.data() + 5, in.size() - 5, raw, out);
}

}  // namespace

// --- messages ------------------------------------------------------------------------------------------------

std::vector<std::uint8_t> encodeXferRequest(const XferRequest& m) {
    SaveWriter w = header(MsgType::XferRequest);
    w.u32(m.session);
    w.u64(m.fingerprint);
    w.u8(m.stage);
    w.u32(static_cast<std::uint32_t>(m.want.size()));
    std::uint8_t b = 0;
    for (std::size_t i = 0; i < m.want.size(); ++i) {
        if (m.want[i]) b |= static_cast<std::uint8_t>(1u << (i & 7));
        if ((i & 7) == 7 || i + 1 == m.want.size()) {
            w.u8(b);
            b = 0;
        }
    }
    return std::move(w.data());
}

XferRequest decodeXferRequest(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::XferRequest);
    XferRequest m;
    m.session = r.u32();
    m.fingerprint = r.u64();
    m.stage = r.u8();
    const std::uint32_t n = r.u32();
    if (n > formats::kTransferMaxFiles || m.stage > 1) throw SaveError("transfer: bad request");
    m.want.assign(n, false);
    std::uint8_t b = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        if ((i & 7) == 0) b = r.u8();
        m.want[i] = (b >> (i & 7)) & 1;
    }
    return m;
}

std::vector<std::uint8_t> encodeXferOffer(const XferOffer& m) {
    SaveWriter w = header(MsgType::XferOffer);
    w.u32(m.session);
    w.u64(m.fingerprint);
    w.u8(m.ok ? 1 : 0);
    w.str(m.refusal.substr(0, 200));
    w.u32(m.entries);
    w.u64(m.sendBytes);
    return std::move(w.data());
}

XferOffer decodeXferOffer(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::XferOffer);
    XferOffer m;
    m.session = r.u32();
    m.fingerprint = r.u64();
    m.ok = r.u8() != 0;
    m.refusal = limited(r, 200);
    m.entries = r.u32();
    m.sendBytes = r.u64();
    return m;
}

std::vector<std::uint8_t> encodeXferChunk(std::uint32_t session, std::uint8_t stage, std::uint32_t seq, bool last, std::span<const std::uint8_t> data) {
    SaveWriter w = header(MsgType::XferChunk);
    w.u32(session);
    w.u8(stage);
    w.u32(seq);
    w.u8(last ? 1 : 0);
    w.u16(static_cast<std::uint16_t>(data.size()));
    w.bytes(data.data(), data.size());
    return std::move(w.data());
}

XferChunk decodeXferChunk(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::XferChunk);
    XferChunk c;
    c.session = r.u32();
    c.stage = r.u8();
    c.seq = r.u32();
    c.last = r.u8() != 0;
    const std::uint16_t n = r.u16();
    if (c.stage > 1 || n > kXferChunk) throw SaveError("transfer: bad chunk");
    c.data = r.take(n);
    return c;
}

std::vector<std::uint8_t> encodeXferAck(const XferAck& m) {
    SaveWriter w = header(MsgType::XferAck);
    w.u32(m.session);
    w.u8(m.stage);
    w.u32(m.base);
    w.bytes(m.bits.data(), m.bits.size());
    return std::move(w.data());
}

XferAck decodeXferAck(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::XferAck);
    XferAck a;
    a.session = r.u32();
    a.stage = r.u8();
    a.base = r.u32();
    r.bytes(a.bits.data(), a.bits.size());
    if (a.stage > 1) throw SaveError("transfer: bad ack");
    return a;
}

std::vector<std::uint8_t> encodeXferCancel(std::uint32_t session, const std::string& reason) {
    SaveWriter w = header(MsgType::XferCancel);
    w.u32(session);
    w.str(reason.substr(0, 200));
    return std::move(w.data());
}

std::pair<std::uint32_t, std::string> decodeXferCancel(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::XferCancel);
    const std::uint32_t s = r.u32();
    return {s, limited(r, 200)};
}

std::vector<std::uint8_t> encodeXferDone(std::uint32_t session) {
    SaveWriter w = header(MsgType::XferDone);
    w.u32(session);
    return std::move(w.data());
}

std::uint32_t decodeXferDone(std::span<const std::uint8_t> d) {
    SaveReader r = body(d, MsgType::XferDone);
    return r.u32();
}

std::uint32_t xferSessionOf(std::span<const std::uint8_t> d) {
    if (d.size() < 9) return 0;
    return d[5] | (d[6] << 8) | (d[7] << 16) | (std::uint32_t(d[8]) << 24);
}

std::vector<std::uint8_t> encodeTransferManifest(const formats::TransferManifest& m) {
    SaveWriter w;
    w.u64(m.fingerprint);
    w.u32(static_cast<std::uint32_t>(m.entries.size()));
    for (const formats::TransferEntry& e : m.entries) {
        w.str(e.role);
        w.str(e.dest);
        w.u64(e.size);
        w.u64(e.hash);
        w.u8(static_cast<std::uint8_t>(e.kind));
        w.str(e.localRel);
    }
    return std::move(w.data());
}

formats::TransferManifest decodeTransferManifest(std::span<const std::uint8_t> d) {
    SaveReader r(d);
    formats::TransferManifest m;
    m.fingerprint = r.u64();
    const std::uint32_t n = r.u32();
    if (n > formats::kTransferMaxFiles) throw SaveError("transfer: too many files");
    m.entries.reserve(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        formats::TransferEntry e;
        e.role = limited(r, 300);
        e.dest = limited(r, 240);
        e.size = r.u64();
        e.hash = r.u64();
        const std::uint8_t k = r.u8();
        if (k > 1) throw SaveError("transfer: bad entry");
        e.kind = static_cast<formats::TransferKind>(k);
        e.localRel = limited(r, 240);
        m.entries.push_back(std::move(e));
    }
    if (!r.atEnd()) throw SaveError("transfer: trailing bytes");
    return m;
}

// --- the reliable chunk stream ---------------------------------------------------------------------------------

XferLimits xferLimits(bool relayed) {
    XferLimits l;
    if (relayed) {
        l.bytesPerSec = 24u << 10;
        l.window = 16;
    }
    return l;
}

std::uint32_t ChunkSender::chunkCount() const {
    if (complete_) return buf_.empty() ? 1u : static_cast<std::uint32_t>((buf_.size() + kXferChunk - 1) / kXferChunk);
    return static_cast<std::uint32_t>(buf_.size() / kXferChunk);
}

std::size_t ChunkSender::bytesWanted(const XferLimits& lim) const {
    if (complete_) return 0;
    const std::size_t target = (static_cast<std::size_t>(base_) + static_cast<std::size_t>(lim.window) + 1) * kXferChunk;
    return target > buf_.size() ? target - buf_.size() : 0;
}

bool ChunkSender::done() const { return complete_ && base_ >= chunkCount(); }

std::uint64_t ChunkSender::ackedBytes() const { return std::min<std::uint64_t>(std::uint64_t(base_) * kXferChunk, buf_.size()); }

void ChunkSender::poll(std::uint64_t now, const XferLimits& lim, const std::function<void(std::uint32_t, bool, std::span<const std::uint8_t>)>& send) {
    const double burst = std::max(4.0 * kXferChunk, lim.bytesPerSec * 0.05);
    if (lastRefill_ == 0) {
        lastRefill_ = now;
        lastProgress_ = now;
        tokens_ = burst;
    }
    tokens_ = std::min(burst, tokens_ + double(now - lastRefill_) * lim.bytesPerSec / 1000.0);
    lastRefill_ = now;
    const std::uint32_t count = chunkCount();
    auto emit = [&](std::uint32_t seq) {
        const std::size_t a = std::size_t(seq) * kXferChunk, b = std::min(buf_.size(), a + kXferChunk);
        const bool last = complete_ && seq + 1 == count;
        send(seq, last, std::span<const std::uint8_t>(buf_.data() + std::min(a, buf_.size()), b > a ? b - a : 0));
        tokens_ -= double(std::max<std::size_t>(b > a ? b - a : 0, 64));
    };
    // Resends: fast-retransmit on >= 3 higher SACKs, or unacked chunks older than the timeout (longer after each resend).
    const std::uint64_t rto = static_cast<std::uint64_t>(std::clamp(srtt_ * 2 + 60, 120, 3000));
    const std::uint64_t fastMinAge = static_cast<std::uint64_t>(std::clamp(srtt_ / 2, 20, 250));
    for (auto& [seq, f] : flight_) {
        if (f.acked) continue;
        const bool fast = f.sends == 1 && f.sacksAfter >= 3 && now - f.sentAt >= fastMinAge;
        const bool timedOut = now - f.sentAt >= rto * static_cast<std::uint64_t>(std::min(f.sends, 4));
        if (!fast && !timedOut) continue;
        if (tokens_ < kXferChunk) break;
        emit(seq);
        f.sentAt = now;
        f.sacksAfter = 0;
        ++f.sends;
    }
    while (next_ < count && next_ < base_ + static_cast<std::uint32_t>(lim.window) && tokens_ >= kXferChunk) {
        emit(next_);
        flight_[next_] = {now, 1, false};
        ++next_;
    }
}

void ChunkSender::onAck(const XferAck& a, std::uint64_t now) {
    bool progress = false;
    auto sample = [&](const Flight& f) {
        if (f.sends == 1) srtt_ = (7 * srtt_ + static_cast<int>(std::min<std::uint64_t>(now - f.sentAt, 5000))) / 8;
    };
    const std::uint32_t upto = std::min(a.base, next_);
    while (base_ < upto) {
        if (auto it = flight_.find(base_); it != flight_.end()) {
            if (!it->second.acked) sample(it->second);
            flight_.erase(it);
        }
        ++base_;
        progress = true;
    }
    std::array<std::uint32_t, 256> newSacks{};
    int nNewSacks = 0;
    for (int i = 0; i < 256; ++i) {
        if (!((a.bits[static_cast<std::size_t>(i >> 3)] >> (i & 7)) & 1)) continue;
        const std::uint32_t s = a.base + 1 + static_cast<std::uint32_t>(i);
        const auto it = flight_.find(s);
        if (it == flight_.end() || it->second.acked) continue;
        sample(it->second);
        it->second.acked = true;
        newSacks[static_cast<std::size_t>(nNewSacks++)] = s;
        progress = true;
    }
    if (nNewSacks > 0) {
        // Count every newly acknowledged higher sequence per gap (a single coalesced ACK can SACK 3+ chunks).
        for (auto& [seq, f] : flight_) {
            if (seq >= newSacks[static_cast<std::size_t>(nNewSacks - 1)]) break;
            if (f.acked) continue;
            int higher = 0;
            for (int k = nNewSacks - 1; k >= 0 && newSacks[static_cast<std::size_t>(k)] > seq; --k) ++higher;
            f.sacksAfter = static_cast<std::uint8_t>(std::min<int>(255, int(f.sacksAfter) + higher));
        }
    }
    for (auto it = flight_.find(base_); it != flight_.end() && it->first == base_ && it->second.acked; it = flight_.find(base_)) {
        flight_.erase(it);
        ++base_;
    }
    if (progress) lastProgress_ = now;
}

bool ChunkReceiver::onChunk(std::uint32_t seq, bool last, std::span<const std::uint8_t> data, std::size_t limit) {
    started_ = true;
    if (data.size() > kXferChunk || (!last && data.size() != kXferChunk)) return false;
    if (std::uint64_t(seq) * kXferChunk + data.size() > limit) return false;
    if (last) {
        if (lastSeq_ >= 0 && lastSeq_ != seq) return false;
        lastSeq_ = seq;
    }
    if (lastSeq_ >= 0 && seq > lastSeq_) return false;
    if (seq < base_ || seq >= base_ + 1024) return true;  // a duplicate / too far ahead (comes again)
    pending_.emplace(seq, std::vector<std::uint8_t>(data.begin(), data.end()));
    for (auto it = pending_.find(base_); it != pending_.end(); it = pending_.find(base_)) {
        ready_.insert(ready_.end(), it->second.begin(), it->second.end());
        received_ += it->second.size();
        pending_.erase(it);
        ++base_;
    }
    return true;
}

XferAck ChunkReceiver::ack(std::uint32_t session, std::uint8_t stage) const {
    XferAck a;
    a.session = session;
    a.stage = stage;
    a.base = base_;
    for (const auto& [seq, d] : pending_) {
        const std::uint32_t i = seq - base_ - 1;
        if (seq > base_ && i < 256) a.bits[i >> 3] |= static_cast<std::uint8_t>(1u << (i & 7));
    }
    return a;
}

// --- host ------------------------------------------------------------------------------------------------------

FileSender::FileSender(Transport& t, int peer, std::uint32_t session, formats::TransferManifest offer, ReadFile read, std::uint64_t now)
    : t_(t), peer_(peer), session_(session), offer_(std::move(offer)), read_(std::move(read)), lastHeard_(now) {
    XferOffer o;
    o.session = session_;
    o.fingerprint = offer_.fingerprint;
    o.ok = offer_.refusal.empty() && !offer_.entries.empty();
    o.refusal = offer_.refusal;
    o.entries = static_cast<std::uint32_t>(offer_.entries.size());
    o.sendBytes = offer_.sendBytes();
    const auto msg = encodeXferOffer(o);
    t_.send(peer_, msg);
    lastOffer_ = now;
    if (!o.ok) {
        state_ = State::Failed;
        error_ = o.refusal.empty() ? std::string("nothing to send") : o.refusal;
        return;
    }
    stream_[0].payload() = packBlock(encodeTransferManifest(offer_));
    stream_[0].finish();
}

void FileSender::fail(const std::string& why, bool tell) {
    if (finished()) return;
    state_ = State::Failed;
    error_ = why;
    if (tell) {
        const auto c = encodeXferCancel(session_, why);
        for (int i = 0; i < 3; ++i) t_.send(peer_, c);
    }
}

void FileSender::cancel(const std::string& reason) { fail(reason, true); }

void FileSender::onMessage(MsgType type, std::span<const std::uint8_t> d, std::uint64_t now) {
    if (xferSessionOf(d) != session_) return;
    try {
        if (type == MsgType::XferCancel) {
            fail("the joiner cancelled: " + decodeXferCancel(d).second, false);
            return;
        }
        if (finished()) {
            if (type == MsgType::XferRequest && state_ == State::Failed) {  // tell a late joiner again
                const auto c = encodeXferCancel(session_, error_);
                t_.send(peer_, c);
            }
            return;
        }
        lastHeard_ = now;
        if (type == MsgType::XferRequest) {
            const XferRequest r = decodeXferRequest(d);
            if (r.fingerprint != offer_.fingerprint) return fail("the host chose another map", true);
            if (r.stage == 0) {
                if (now - lastOffer_ >= 200) {
                    XferOffer o;
                    o.session = session_;
                    o.fingerprint = offer_.fingerprint;
                    o.ok = true;
                    o.entries = static_cast<std::uint32_t>(offer_.entries.size());
                    o.sendBytes = offer_.sendBytes();
                    const auto msg = encodeXferOffer(o);
                    t_.send(peer_, msg);
                    lastOffer_ = now;
                }
                return;
            }
            if (state_ == State::Files) return;  // (a repeated request)
            if (r.want.size() != offer_.entries.size()) return fail("the joiner asked for unknown files", true);
            queue_.clear();
            wantRaw_ = 0;
            for (std::size_t i = 0; i < r.want.size(); ++i) {
                if (!r.want[i]) continue;
                if (offer_.entries[i].kind != formats::TransferKind::Send) return fail("the joiner asked for a file that is not sent", true);
                queue_.push_back(static_cast<int>(i));
                wantRaw_ += offer_.entries[i].size;
            }
            if (queue_.empty()) return fail("the joiner asked for nothing", true);
            state_ = State::Files;
        } else if (type == MsgType::XferAck) {
            const XferAck a = decodeXferAck(d);
            stream_[a.stage].onAck(a, now);
        } else if (type == MsgType::XferDone) {
            state_ = State::Done;
        }
    } catch (const SaveError&) {
        // malformed: ignore
    }
}

void FileSender::produce(std::size_t bytes) {
    ChunkSender& s = stream_[1];
    const std::size_t target = s.payload().size() + bytes;
    while (s.payload().size() < target && queuePos_ < queue_.size()) {
        const int idx = queue_[queuePos_++];
        const formats::TransferEntry& e = offer_.entries[static_cast<std::size_t>(idx)];
        std::vector<std::uint8_t> raw;
        if (!read_ || !read_(e, raw) || raw.size() != e.size || formats::contentHashBytes(raw.data(), raw.size()) != e.hash)
            return fail("the host's file " + e.dest + " changed or cannot be read", true);
        std::vector<std::uint8_t> z;
        const bool packed = formats::deflateZlib(raw.data(), raw.size(), z);
        const auto& data = packed ? z : raw;
        SaveWriter w;
        w.u32(static_cast<std::uint32_t>(idx));
        w.u32(static_cast<std::uint32_t>(raw.size()));
        w.u8(packed ? 1 : 0);
        w.u32(static_cast<std::uint32_t>(data.size()));
        w.bytes(data.data(), data.size());
        auto& p = s.payload();
        p.insert(p.end(), w.data().begin(), w.data().end());
        segments_.push_back({p.size(), e.size});
    }
    if (queuePos_ >= queue_.size()) s.finish();
}

void FileSender::poll(std::uint64_t now) {
    if (finished()) return;
    if (now - lastHeard_ > kXferTimeoutMs) return fail("the joiner stopped answering", true);
    const XferLimits lim = xferLimits(t_.relayed(peer_));
    auto sender = [&](std::uint8_t stage) {
        return [this, stage](std::uint32_t seq, bool last, std::span<const std::uint8_t> data) {
            const auto c = encodeXferChunk(session_, stage, seq, last, data);
            t_.send(peer_, c);
            sentBytes_ += c.size();
        };
    };
    if (!stream_[0].done()) stream_[0].poll(now, lim, sender(0));
    if (state_ == State::Offer && stream_[0].done()) state_ = State::WaitWant;
    if (state_ == State::Files) {
        produce(stream_[1].bytesWanted(lim));
        if (finished()) return;
        stream_[1].poll(now, lim, sender(1));
    }
}

float FileSender::progress() const {
    if (state_ == State::Done) return 1.0f;
    if (state_ != State::Files || wantRaw_ == 0) return 0.0f;
    const std::uint64_t acked = stream_[1].ackedBytes();
    std::uint64_t raw = 0, prevEnd = 0;
    for (const Segment& s : segments_) {
        if (s.end <= acked) raw += s.raw;
        else if (acked > prevEnd) raw += s.raw * (acked - prevEnd) / std::max<std::uint64_t>(1, s.end - prevEnd);
        prevEnd = s.end;
    }
    return std::min(1.0f, static_cast<float>(double(raw) / double(wantRaw_)));
}

// --- joiner ----------------------------------------------------------------------------------------------------

FileReceiver::FileReceiver(Transport& t, int hostPeer, std::uint64_t fingerprint, std::uint32_t session, Hooks hooks, std::uint64_t now)
    : t_(t), host_(hostPeer), fp_(fingerprint), session_(session), hooks_(std::move(hooks)), lastProgress_(now) {}

void FileReceiver::fail(const std::string& why, bool tell) {
    if (finished()) return;
    state_ = State::Failed;
    error_ = why;
    if (tell) {
        const auto c = encodeXferCancel(session_, why);
        for (int i = 0; i < 3; ++i) t_.send(host_, c);
    }
}

void FileReceiver::cancel(const std::string& reason) { fail(reason, true); }

void FileReceiver::finish(std::uint64_t now) {
    std::string err;
    if (!hooks_.commit || !hooks_.commit(err)) return fail(err.empty() ? std::string("the files did not pass the check") : err, true);
    state_ = State::Done;
    doneRaw_ = wantRaw_;
    partRaw_ = 0;
    const auto m = encodeXferDone(session_);
    t_.send(host_, m);
    doneSends_ = 1;
    doneSentAt_ = now;
}

void FileReceiver::parseFiles(std::uint64_t now) {
    std::vector<std::uint8_t>& buf = stream_[1].ready();
    partRaw_ = 0;
    while (state_ == State::Files && buf.size() - parsePos_ >= 13) {
        const std::uint8_t* h = buf.data() + parsePos_;
        auto u32 = [](const std::uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (std::uint32_t(p[3]) << 24); };
        const std::uint32_t idx = u32(h), raw = u32(h + 4), len = u32(h + 9);
        const std::uint8_t method = h[8];
        if (idx >= offer_.entries.size() || !want_[idx] || got_[idx] || raw != offer_.entries[idx].size || raw > formats::kTransferMaxFile ||
            (method == 0 ? len != raw : (method != 1 || len > raw)))
            return fail("the host sent a file that was not asked for", true);
        const std::size_t avail = buf.size() - parsePos_ - 13;
        if (avail < len) {
            partRaw_ = len ? std::uint64_t(raw) * avail / len : 0;
            break;
        }
        std::vector<std::uint8_t> bytes;
        if (method == 0) bytes.assign(h + 13, h + 13 + len);
        else if (!formats::inflateZlib(h + 13, len, raw, bytes)) return fail(offer_.entries[idx].dest + ": cannot unpack", true);
        std::string err;
        if (!hooks_.store || !hooks_.store(offer_, static_cast<int>(idx), bytes, err)) return fail(err, true);
        got_[idx] = true;
        ++gotCount_;
        doneRaw_ += raw;
        parsePos_ += 13 + len;
    }
    if (state_ != State::Files) return;
    if (parsePos_ > (1u << 20)) {  // drop what is consumed
        buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(parsePos_));
        parsePos_ = 0;
    }
    if (gotCount_ == wantCount_) {
        if (stream_[1].done()) finish(now);
    } else if (stream_[1].done()) {
        fail("the host's data ended early", true);
    }
}

void FileReceiver::onMessage(MsgType type, std::span<const std::uint8_t> d, std::uint64_t now) {
    if (xferSessionOf(d) != session_ || finished()) return;
    try {
        if (type == MsgType::XferCancel) return fail(decodeXferCancel(d).second, false);
        if (type == MsgType::XferOffer) {
            const XferOffer o = decodeXferOffer(d);
            if (o.fingerprint != fp_) return;
            offerSeen_ = true;
            lastProgress_ = now;
            if (!o.ok) return fail(o.refusal.empty() ? std::string("the host cannot send these files") : o.refusal, false);
            if (o.sendBytes > formats::kTransferMaxTotal || o.entries > formats::kTransferMaxFiles) return fail("the host offered too much", true);
            if (state_ == State::Requesting) state_ = State::Offer;
            return;
        }
        if (type != MsgType::XferChunk) return;
        const XferChunk c = decodeXferChunk(d);
        if (c.stage == 1 && state_ != State::Files) return;
        if (c.stage == 0 && state_ == State::Files) {
            unacked_ |= 1;  // (the host still resends offer chunks: ack them again)
            return;
        }
        const std::size_t limit = c.stage == 0 ? kXferMaxManifest : static_cast<std::size_t>(stage1Limit_);
        const std::uint64_t before = stream_[c.stage].received();
        if (!stream_[c.stage].onChunk(c.seq, c.last, c.data, limit)) return fail("bad data from the host", true);
        unacked_ |= 1 << c.stage;
        if (stream_[c.stage].received() != before || stream_[c.stage].done()) lastProgress_ = now;
        if (c.stage == 0) {
            if (state_ == State::Requesting) state_ = State::Offer;
            if (!stream_[0].done()) return;
            std::vector<std::uint8_t> raw;
            if (!unpackBlock(stream_[0].ready(), kXferMaxManifest, raw)) return fail("cannot read the host's file list", true);
            try {
                offer_ = decodeTransferManifest(raw);
            } catch (const SaveError&) {
                return fail("cannot read the host's file list", true);
            }
            if (offer_.fingerprint != fp_) return fail("the host's file list is for another map", true);
            std::string refusal;
            bool missing = false;
            if (!hooks_.plan || !hooks_.plan(offer_, want_, refusal, missing)) {
                missingOriginal_ = missing;
                return fail(refusal.empty() ? std::string("cannot use the host's files") : refusal, true);
            }
            want_.resize(offer_.entries.size(), false);
            got_.assign(offer_.entries.size(), false);
            wantCount_ = 0;
            wantRaw_ = 0;
            for (std::size_t i = 0; i < want_.size(); ++i)
                if (want_[i]) {
                    ++wantCount_;
                    wantRaw_ += offer_.entries[i].size;
                }
            if (wantCount_ == 0) return finish(now);
            stage1Limit_ = wantRaw_ + 13ull * static_cast<std::uint64_t>(wantCount_) + 64;
            state_ = State::Files;
            lastRequest_ = 0;
            return;
        }
        parseFiles(now);
    } catch (const SaveError&) {
        // malformed: ignore
    }
}

void FileReceiver::poll(std::uint64_t now) {
    if (state_ == State::Done) {
        if (doneSends_ < 5 && now - doneSentAt_ >= 200) {  // (the host may miss one)
            const auto m = encodeXferDone(session_);
            t_.send(host_, m);
            ++doneSends_;
            doneSentAt_ = now;
        }
        return;
    }
    if (finished()) return;
    if (now - lastProgress_ > kXferTimeoutMs) return fail("the transfer stalled: no data from the host for 20 s", true);
    if (now - lastRequest_ >= kRequestEveryMs) {
        XferRequest r;
        r.session = session_;
        r.fingerprint = fp_;
        bool ask = false;
        if (state_ == State::Requesting || (state_ == State::Offer && !offerSeen_ && !stream_[0].started())) ask = true;
        else if (state_ == State::Files && !stream_[1].started()) {
            r.stage = 1;
            r.want = want_;
            ask = true;
        }
        if (ask) {
            const auto m = encodeXferRequest(r);
            t_.send(host_, m);
            lastRequest_ = now;
        }
    }
    const bool keepAlive = now - lastAck_ >= kAckKeepAliveMs;
    if ((unacked_ && now - lastAck_ >= 20) || keepAlive) {
        for (std::uint8_t s = 0; s < 2; ++s) {
            if (!stream_[s].started() || (!(unacked_ & (1 << s)) && !(keepAlive && (s == 1 || state_ != State::Files)))) continue;
            const auto a = encodeXferAck(stream_[s].ack(session_, s));
            t_.send(host_, a);
        }
        unacked_ = 0;
        lastAck_ = now;
    }
}

float FileReceiver::progress() const {
    if (state_ == State::Done) return 1.0f;
    if (state_ != State::Files || wantRaw_ == 0) return 0.0f;
    return std::min(1.0f, static_cast<float>(double(doneRaw_ + partRaw_) / double(wantRaw_)));
}

}  // namespace d2k::net
