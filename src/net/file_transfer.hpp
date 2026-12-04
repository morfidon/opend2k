#pragma once
// In-lobby transfer of community content (docs/multiplayer.md section 14): a joiner whose files for the host's map /
// mission are Missing or Different gets them from the host over the lobby's own transport (UDP, the loopback, or
// the internet transport - direct or through the online server's relay, which only forwards the datagrams: nothing
// is stored on a server).
//
// A transfer is a session (a number the joiner picks) for one content fingerprint, in two stages, each a reliable
// byte stream of numbered 1000-byte chunks (selective repeat: the joiner acks "every chunk below N" plus a bitmap
// of the next 256; the host resends what is not acked after a timeout measured from the round trips, keeps a window
// of chunks in flight and a byte rate, both lower when the peer is relayed):
//   stage 0: XferRequest(F) -> XferOffer (ok / refusal) + the offer (formats::TransferManifest: download places,
//            sizes, hashes, Send / Local) as a zlib stream;
//   stage 1: XferRequest(F, wanted entries) -> the wanted files, each a segment {index, size, method, length, data}
//            (zlib when it shrinks, else stored), compressed lazily as the window needs them;
//   XferDone (every file passed its checks and the whole set gives the fingerprint), XferCancel either way.
// The joiner checks everything the host sends (formats/content_transfer.hpp) - the host is not trusted.
// Pure: a Transport and the caller's clock; the files are reached through callbacks.

#include "formats/content_transfer.hpp"
#include "net/protocol.hpp"
#include "net/transport.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace d2k::net {

inline constexpr std::size_t kXferChunk = 1000;          // payload bytes per chunk (fits the relay and every MTU)
inline constexpr std::uint32_t kXferTimeoutMs = 20000;   // no progress this long: the transfer fails
inline constexpr std::size_t kXferMaxManifest = 4u << 20; // the offer stream

// --- messages ------------------------------------------------------------------------------------------------
struct XferRequest {
    std::uint32_t session = 0;
    std::uint64_t fingerprint = 0;
    std::uint8_t stage = 0;
    std::vector<bool> want;  // stage 1: one flag per offer entry
};
struct XferOffer {
    std::uint32_t session = 0;
    std::uint64_t fingerprint = 0;
    bool ok = false;
    std::string refusal;
    std::uint32_t entries = 0;
    std::uint64_t sendBytes = 0;
};
struct XferChunk {
    std::uint32_t session = 0;
    std::uint8_t stage = 0;
    std::uint32_t seq = 0;
    bool last = false;
    std::span<const std::uint8_t> data;  // into the datagram
};
struct XferAck {
    std::uint32_t session = 0;
    std::uint8_t stage = 0;
    std::uint32_t base = 0;              // every chunk below it arrived
    std::array<std::uint8_t, 32> bits{};  // bit i: chunk base + 1 + i arrived
};

std::vector<std::uint8_t> encodeXferRequest(const XferRequest& m);
std::vector<std::uint8_t> encodeXferOffer(const XferOffer& m);
std::vector<std::uint8_t> encodeXferChunk(std::uint32_t session, std::uint8_t stage, std::uint32_t seq, bool last,
                                          std::span<const std::uint8_t> data);
std::vector<std::uint8_t> encodeXferAck(const XferAck& m);
std::vector<std::uint8_t> encodeXferCancel(std::uint32_t session, const std::string& reason);
std::vector<std::uint8_t> encodeXferDone(std::uint32_t session);
// Decoders throw game::SaveError on malformed data.
XferRequest decodeXferRequest(std::span<const std::uint8_t> d);
XferOffer decodeXferOffer(std::span<const std::uint8_t> d);
XferChunk decodeXferChunk(std::span<const std::uint8_t> d);
XferAck decodeXferAck(std::span<const std::uint8_t> d);
std::pair<std::uint32_t, std::string> decodeXferCancel(std::span<const std::uint8_t> d);
std::uint32_t decodeXferDone(std::span<const std::uint8_t> d);
// The session number of any transfer message (0 when it has none / is malformed).
std::uint32_t xferSessionOf(std::span<const std::uint8_t> d);

// The offer as bytes (never the host's own paths). decode throws game::SaveError, also past the limits.
std::vector<std::uint8_t> encodeTransferManifest(const formats::TransferManifest& m);
formats::TransferManifest decodeTransferManifest(std::span<const std::uint8_t> d);

// --- the reliable chunk stream ---------------------------------------------------------------------------------
struct XferLimits {
    std::uint32_t bytesPerSec = 3u << 20;
    int window = 128;  // chunks in flight
};
XferLimits xferLimits(bool relayed);  // relayed: 24 KB/s and 16 chunks (the server allows 48 KB/s per link)

class ChunkSender {
public:
    // The stream's bytes so far; `complete` once nothing more will be added.
    std::vector<std::uint8_t>& payload() { return buf_; }
    void finish() { complete_ = true; }
    bool complete() const { return complete_; }
    // Chunks the window could take now beyond what the payload holds (the producer adds bytes for them).
    std::size_t bytesWanted(const XferLimits& lim) const;
    // Sends what the window, the rate and the resend timers allow; `send(seq, last, data)`.
    void poll(std::uint64_t now, const XferLimits& lim, const std::function<void(std::uint32_t, bool, std::span<const std::uint8_t>)>& send);
    void onAck(const XferAck& a, std::uint64_t now);
    bool done() const;
    std::uint64_t ackedBytes() const;  // the stream bytes the receiver has, in order
    std::uint64_t lastProgress() const { return lastProgress_; }
    int rttMs() const { return srtt_; }

private:
    std::uint32_t chunkCount() const;  // chunks that can be sent now (full ones, plus the last one when complete)
    std::vector<std::uint8_t> buf_;
    bool complete_ = false;
    std::uint32_t base_ = 0, next_ = 0;
    struct Flight {
        std::uint64_t sentAt = 0;
        int sends = 0;
        bool acked = false;
        std::uint8_t sacksAfter = 0;  // distinct higher-seq SACKs seen since last send (3 -> fast retransmit)
    };
    std::map<std::uint32_t, Flight> flight_;  // seq -> state, for base_ <= seq < next_
    double tokens_ = 0;
    std::uint64_t lastRefill_ = 0, lastProgress_ = 0;
    int srtt_ = 300;
};

class ChunkReceiver {
public:
    // A chunk: false = a protocol error (a short chunk that is not the last, past the limit).
    bool onChunk(std::uint32_t seq, bool last, std::span<const std::uint8_t> data, std::size_t limit);
    // The bytes received in order and not taken yet.
    std::vector<std::uint8_t>& ready() { return ready_; }
    std::uint64_t received() const { return received_; }  // in-order bytes so far
    bool done() const { return lastSeq_ >= 0 && base_ > static_cast<std::uint32_t>(lastSeq_); }
    XferAck ack(std::uint32_t session, std::uint8_t stage) const;
    bool started() const { return started_; }

private:
    std::uint32_t base_ = 0;
    long long lastSeq_ = -1;
    std::map<std::uint32_t, std::vector<std::uint8_t>> pending_;
    std::vector<std::uint8_t> ready_;
    std::uint64_t received_ = 0;
    bool started_ = false;
};

// --- the host's side: one per joiner ---------------------------------------------------------------------------
class FileSender {
public:
    // Reads a Send entry's bytes (the host's file); false = unreadable or changed since the offer.
    using ReadFile = std::function<bool(const formats::TransferEntry&, std::vector<std::uint8_t>&)>;
    enum class State { Offer, WaitWant, Files, Done, Failed };
    FileSender(Transport& t, int peer, std::uint32_t session, formats::TransferManifest offer, ReadFile read, std::uint64_t now);
    void onMessage(MsgType type, std::span<const std::uint8_t> d, std::uint64_t now);
    void poll(std::uint64_t now);
    void cancel(const std::string& reason);
    State state() const { return state_; }
    bool finished() const { return state_ == State::Done || state_ == State::Failed; }
    std::uint32_t session() const { return session_; }
    std::uint64_t fingerprint() const { return offer_.fingerprint; }
    int peer() const { return peer_; }
    const std::string& error() const { return error_; }
    float progress() const;  // of the files (raw bytes acked / wanted)
    std::uint64_t sentBytes() const { return sentBytes_; }  // datagram payload incl. resends

private:
    void fail(const std::string& why, bool tell);
    void produce(std::size_t bytes);
    Transport& t_;
    int peer_;
    std::uint32_t session_;
    formats::TransferManifest offer_;
    ReadFile read_;
    State state_ = State::Offer;
    std::string error_;
    ChunkSender stream_[2];
    std::vector<int> queue_;  // stage 1: the wanted entries not compressed yet
    std::size_t queuePos_ = 0;
    struct Segment {
        std::uint64_t end = 0, raw = 0;
    };
    std::vector<Segment> segments_;
    std::uint64_t wantRaw_ = 0, lastHeard_ = 0, sentBytes_ = 0, lastOffer_ = 0;
};

// --- the joiner's side ------------------------------------------------------------------------------------------
class FileReceiver {
public:
    struct Hooks {
        // The offer arrived: which entries to fetch (formats::planTransfer). False + reason: refused (missingOriginal:
        // this machine lacks an original file of the choice).
        std::function<bool(const formats::TransferManifest&, std::vector<bool>& want, std::string& refusal, bool& missingOriginal)> plan;
        // A file arrived (inflated): check and store it (formats::storeTransferFile).
        std::function<bool(const formats::TransferManifest&, int index, const std::vector<std::uint8_t>&, std::string& error)> store;
        // Everything is there: check the whole set against the fingerprint and move it into place.
        std::function<bool(std::string& error)> commit;
    };
    enum class State { Requesting, Offer, Files, Done, Failed };
    FileReceiver(Transport& t, int hostPeer, std::uint64_t fingerprint, std::uint32_t session, Hooks hooks, std::uint64_t now);
    void onMessage(MsgType type, std::span<const std::uint8_t> d, std::uint64_t now);
    void poll(std::uint64_t now);
    void cancel(const std::string& reason);  // tells the host
    State state() const { return state_; }
    bool finished() const { return state_ == State::Done || state_ == State::Failed; }
    std::uint32_t session() const { return session_; }
    std::uint64_t fingerprint() const { return fp_; }
    const std::string& error() const { return error_; }
    bool missingOriginal() const { return missingOriginal_; }
    // 0..1 over the wanted bytes (the offer stage counts as the first few percent).
    float progress() const;
    std::uint64_t doneBytes() const { return doneRaw_; }
    std::uint64_t totalBytes() const { return wantRaw_; }

private:
    void fail(const std::string& why, bool tell);
    void parseFiles(std::uint64_t now);
    void finish(std::uint64_t now);
    Transport& t_;
    int host_;
    std::uint64_t fp_;
    std::uint32_t session_;
    Hooks hooks_;
    State state_ = State::Requesting;
    std::string error_;
    bool missingOriginal_ = false;
    ChunkReceiver stream_[2];
    formats::TransferManifest offer_;
    std::vector<bool> want_;
    std::vector<bool> got_;
    int wantCount_ = 0, gotCount_ = 0;
    std::uint64_t wantRaw_ = 0, doneRaw_ = 0, partRaw_ = 0, stage1Limit_ = 0;
    std::size_t parsePos_ = 0;
    std::uint64_t lastRequest_ = 0, lastAck_ = 0, lastProgress_ = 0, doneSentAt_ = 0;
    int unacked_ = 0, doneSends_ = 0;
    bool offerSeen_ = false;
};

}  // namespace d2k::net
