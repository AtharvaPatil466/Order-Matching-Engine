#pragma once
// ReplicationWire — what a primary and its standby say to each other
// (ReplicationLink.h). TCP, frames of:
//
//   magic u32 "OBRL" | version u16 | type u16 | payload length u32 | crc u32 | payload
//
// all big-endian; the CRC-32C covers the 12 bytes before it and the payload.
// The standby says Hello, the primary Welcome or Refuse; then the primary sends
// Batches (an empty one when idle, so that silence means a dead peer) and the
// standby answers with Acks. Either may Refuse at any time, which ends the
// connection.
//
// With a quorum (ReplicationQuorum.h) the replica says Join instead of Hello,
// and is sent Appends, which carry the commit index, and answers each with an
// AppendReply. A candidate says VoteRequest and hears VoteGrant or Refuse. A
// phase 1 build drops all of these as unknown types.
//
// A replica that lacks records the primary has no more (a checkpoint dropped
// them) is sent the primary's files instead of an Append (QuorumCopy.h):
// CopyBegin, then CopyData until all bytes are there, each answered by a
// CopyAck. A node with an empty disk says Ask and hears Tell, or TellBlank from
// one that is no better off (QuorumCore.h).
//
// A Batch carries journal records as the 150 bytes they are on disk
// (JournalEntry), in host order like the file: the handshake compares the
// journal format, and both ends are little-endian (asserted below).
//
// Everything here reads bytes a peer chose. A length is checked against the
// limit of its frame type before anything is allocated, a payload must be
// exactly as long as its own fields say, and text is printable ASCII, since it
// goes to the log.

#include "Journal.h"
#include "WireBytes.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace OrderMatcher::repl {

static_assert(std::endian::native == std::endian::little,
              "journal records travel in host order; a big-endian host needs them swapped");

inline constexpr uint32_t kMagic            = 0x4F42524C;   // "OBRL"
inline constexpr uint16_t kVersion          = 1;
inline constexpr size_t   kFrameHeaderBytes = 16;
inline constexpr size_t   kMaxIdBytes       = 64;
inline constexpr size_t   kMaxReasonBytes   = 512;
inline constexpr size_t   kMaxBatchRecords  = 1024;
inline constexpr size_t   kHelloFixedBytes  = 46;
inline constexpr size_t   kBatchFixedBytes  = 36;
inline constexpr size_t   kAppendFixedBytes = 48;
inline constexpr size_t   kAppendReplyBytes = 28;
inline constexpr size_t   kCopyBeginBytes   = 56;
inline constexpr size_t   kMaxCopyBytes     = 128 * 1024;

enum class FrameType : uint16_t {
    Hello = 1, Welcome = 2, Refuse = 3, Batch = 4, Ack = 5,
    // These three say what a Hello says. VoteRequest: `term` is the one asked
    // for, `last` the candidate's. VoteGrant: `term` is the one voted in.
    Join = 6, VoteRequest = 7, VoteGrant = 8,
    Append = 9, AppendReply = 10,
    CopyBegin = 11, CopyData = 12, CopyAck = 13,
    // As a Hello. Tell: the answering node's term and last durable record.
    Ask = 14, Tell = 15, TellBlank = 16
};

struct Frame {
    FrameType            type{};
    std::vector<uint8_t> payload;
};

// Hello (standby) and Welcome (primary; `last` is then its durable index, and
// its term and digest are 0).
struct Hello {
    std::string clusterId, nodeId;
    uint64_t    configHash{0};
    uint32_t    journalFormat{0};
    uint32_t    recordBytes{sizeof(JournalEntry)};
    uint64_t    term{0};
    LogPosition last{};
    uint32_t    lastDigest{0};
};

struct Refuse {
    uint64_t    term{0};   // the refusing node's: how a deposed primary hears of a newer term
    std::string reason;
};

struct Batch {
    uint64_t    term{0};          // the primary's, not older than any record's
    LogPosition previous{};       // the record before the first of these
    uint64_t    durableIndex{0};  // the primary's, for the standby to know its lag
    std::vector<JournalEntry> records;
};

struct Ack {
    uint64_t term{0};
    uint64_t index{0};   // durable and applied on the standby
};

struct Append {
    uint64_t    term{0};          // the primary's
    LogPosition previous{};       // the record before the first of these
    uint32_t    previousDigest{0};   // Journal::recordDigest of it; 0: not known, not checked
    uint64_t    commitIndex{0};
    uint64_t    durableIndex{0};  // the primary's, for the replica to know its lag
    std::vector<JournalEntry> records;
};

struct AppendReply {
    uint64_t    term{0};
    bool        matched{false};
    // matched: durable here and the primary's, through this index (its term is
    // 0). Not: this node lacks `previous`, and the primary may try again from
    // this position or before it.
    LogPosition at{};
};

// The primary's journal through `through`, a committed prefix that starts with
// the checkpoint covering `covered`, then its report store. CopyData is their
// bytes in that order; CopyAck how many have come, as a u64.
struct CopyBegin {
    static constexpr uint64_t kNoStore = UINT64_MAX;   // a witness leads
    uint64_t    term{0};          // the primary's
    LogPosition covered{}, through{};
    uint64_t    journalBytes{0};
    uint64_t    storeBytes{kNoStore};
};

// The longest payload a frame of this type can have; 0: no such type.
inline constexpr size_t maxPayload(uint16_t type) {
    switch (static_cast<FrameType>(type)) {
    case FrameType::Hello:
    case FrameType::Join:
    case FrameType::VoteRequest:
    case FrameType::VoteGrant:
    case FrameType::Ask:
    case FrameType::Tell:
    case FrameType::TellBlank:
    case FrameType::Welcome: return kHelloFixedBytes + 2 * kMaxIdBytes;
    case FrameType::Refuse:  return 8 + kMaxReasonBytes;
    case FrameType::Batch:   return kBatchFixedBytes + kMaxBatchRecords * sizeof(JournalEntry);
    case FrameType::Ack:     return 16;
    case FrameType::Append:  return kAppendFixedBytes + kMaxBatchRecords * sizeof(JournalEntry);
    case FrameType::AppendReply: return kAppendReplyBytes;
    case FrameType::CopyBegin: return kCopyBeginBytes;
    case FrameType::CopyData:  return kMaxCopyBytes;
    case FrameType::CopyAck:   return 8;
    }
    return 0;
}

inline bool printable(const std::string& s) {
    for (const char c : s) {
        if (c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

// ── Encoding ────────────────────────────────────────────────────────────────

// A frame with `payloadBytes` of room; fill data() + kFrameHeaderBytes, then seal.
inline std::vector<uint8_t> newFrame(FrameType type, size_t payloadBytes) {
    std::vector<uint8_t> f(kFrameHeaderBytes + payloadBytes);
    writeU32BE(f.data(), kMagic);
    writeU16BE(f.data() + 4, kVersion);
    writeU16BE(f.data() + 6, static_cast<uint16_t>(type));
    writeU32BE(f.data() + 8, static_cast<uint32_t>(payloadBytes));
    return f;
}

inline uint32_t frameCrc(const uint8_t* header, const uint8_t* payload, size_t n) {
    // One CRC over two ranges: the payload's, folded into the header's.
    uint8_t head[16];
    std::memcpy(head, header, 12);
    writeU32BE(head + 12, computeCRC32(payload, n));
    return computeCRC32(head, sizeof head);
}

inline void sealFrame(std::vector<uint8_t>& f) {
    writeU32BE(f.data() + 12,
               frameCrc(f.data(), f.data() + kFrameHeaderBytes, f.size() - kFrameHeaderBytes));
}

inline std::vector<uint8_t> encode(FrameType type, const Hello& h) {
    auto f = newFrame(type, kHelloFixedBytes + h.clusterId.size() + h.nodeId.size());
    uint8_t* p = f.data() + kFrameHeaderBytes;
    writeU64BE(p, h.configHash);
    writeU32BE(p + 8, h.journalFormat);
    writeU32BE(p + 12, h.recordBytes);
    writeU64BE(p + 16, h.term);
    writeU64BE(p + 24, h.last.index);
    writeU64BE(p + 32, h.last.term);
    writeU32BE(p + 40, h.lastDigest);
    p[44] = static_cast<uint8_t>(h.clusterId.size());
    p[45] = static_cast<uint8_t>(h.nodeId.size());
    std::copy(h.clusterId.begin(), h.clusterId.end(), p + kHelloFixedBytes);
    std::copy(h.nodeId.begin(), h.nodeId.end(), p + kHelloFixedBytes + h.clusterId.size());
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encode(const Refuse& r) {
    const size_t n = std::min(r.reason.size(), kMaxReasonBytes);
    auto f = newFrame(FrameType::Refuse, 8 + n);
    uint8_t* p = f.data() + kFrameHeaderBytes;
    writeU64BE(p, r.term);
    for (size_t i = 0; i < n; ++i) {
        const char c = r.reason[i];
        p[8 + i] = static_cast<uint8_t>(c < 0x20 || c > 0x7e ? '?' : c);
    }
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encode(const Batch& b) {
    auto f = newFrame(FrameType::Batch, kBatchFixedBytes + b.records.size() * sizeof(JournalEntry));
    uint8_t* p = f.data() + kFrameHeaderBytes;
    writeU64BE(p, b.term);
    writeU64BE(p + 8, b.previous.index);
    writeU64BE(p + 16, b.previous.term);
    writeU64BE(p + 24, b.durableIndex);
    writeU32BE(p + 32, static_cast<uint32_t>(b.records.size()));
    if (!b.records.empty())
        std::memcpy(p + kBatchFixedBytes, b.records.data(), b.records.size() * sizeof(JournalEntry));
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encode(const Ack& a) {
    auto f = newFrame(FrameType::Ack, 16);
    writeU64BE(f.data() + kFrameHeaderBytes, a.term);
    writeU64BE(f.data() + kFrameHeaderBytes + 8, a.index);
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encode(const Append& a) {
    auto f = newFrame(FrameType::Append, kAppendFixedBytes + a.records.size() * sizeof(JournalEntry));
    uint8_t* p = f.data() + kFrameHeaderBytes;
    writeU64BE(p, a.term);
    writeU64BE(p + 8, a.previous.index);
    writeU64BE(p + 16, a.previous.term);
    writeU64BE(p + 24, a.commitIndex);
    writeU64BE(p + 32, a.durableIndex);
    writeU32BE(p + 40, a.previousDigest);
    writeU32BE(p + 44, static_cast<uint32_t>(a.records.size()));
    if (!a.records.empty())
        std::memcpy(p + kAppendFixedBytes, a.records.data(), a.records.size() * sizeof(JournalEntry));
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encode(const AppendReply& r) {
    auto f = newFrame(FrameType::AppendReply, kAppendReplyBytes);
    uint8_t* p = f.data() + kFrameHeaderBytes;
    writeU64BE(p, r.term);
    writeU64BE(p + 8, r.at.index);
    writeU64BE(p + 16, r.at.term);
    writeU32BE(p + 24, r.matched ? 1 : 0);
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encode(const CopyBegin& c) {
    auto f = newFrame(FrameType::CopyBegin, kCopyBeginBytes);
    uint8_t* p = f.data() + kFrameHeaderBytes;
    for (const uint64_t v : {c.term, c.covered.index, c.covered.term, c.through.index, c.through.term,
                             c.journalBytes, c.storeBytes}) {
        writeU64BE(p, v);
        p += 8;
    }
    sealFrame(f);
    return f;
}

inline std::vector<uint8_t> encodeCopyAck(uint64_t bytes) {
    auto f = newFrame(FrameType::CopyAck, 8);
    writeU64BE(f.data() + kFrameHeaderBytes, bytes);
    sealFrame(f);
    return f;
}

// ── Decoding: false for a payload no encoder above would have written ───────

inline bool decode(const std::vector<uint8_t>& in, Hello& h) {
    if (in.size() < kHelloFixedBytes) return false;
    const uint8_t* p = in.data();
    const size_t cluster = p[44], node = p[45];
    if (cluster == 0 || cluster > kMaxIdBytes || node == 0 || node > kMaxIdBytes ||
        in.size() != kHelloFixedBytes + cluster + node)
        return false;
    h.configHash    = readU64BE(p);
    h.journalFormat = readU32BE(p + 8);
    h.recordBytes   = readU32BE(p + 12);
    h.term          = readU64BE(p + 16);
    h.last          = {readU64BE(p + 24), readU64BE(p + 32)};
    h.lastDigest    = readU32BE(p + 40);
    const char* text = reinterpret_cast<const char*>(p + kHelloFixedBytes);
    h.clusterId.assign(text, cluster);
    h.nodeId.assign(text + cluster, node);
    return printable(h.clusterId) && printable(h.nodeId);
}

inline bool decode(const std::vector<uint8_t>& in, Refuse& r) {
    if (in.size() < 8 || in.size() > 8 + kMaxReasonBytes) return false;
    r.term = readU64BE(in.data());
    r.reason.assign(reinterpret_cast<const char*>(in.data()) + 8, in.size() - 8);
    return printable(r.reason);
}

// `count` records from `p`. False when one could not have been written.
inline bool decodeRecords(const uint8_t* p, size_t count, std::vector<JournalEntry>& out) {
    out.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* rec = p + i * sizeof(JournalEntry);
        // A bool may hold only 0 or 1; reading any other is undefined.
        if (rec[offsetof(JournalEntry, hidden)] > 1) return false;
        std::memcpy(&out[i], rec, sizeof(JournalEntry));
    }
    return true;
}

// The records' own CRCs, indexes and terms are the receiver's to check
// (Journal::continuesLog).
inline bool decode(const std::vector<uint8_t>& in, Batch& b) {
    if (in.size() < kBatchFixedBytes) return false;
    const uint8_t* p = in.data();
    const size_t count = readU32BE(p + 32);
    if (count > kMaxBatchRecords ||
        in.size() != kBatchFixedBytes + count * sizeof(JournalEntry))
        return false;
    b.term         = readU64BE(p);
    b.previous     = {readU64BE(p + 8), readU64BE(p + 16)};
    b.durableIndex = readU64BE(p + 24);
    return decodeRecords(p + kBatchFixedBytes, count, b.records);
}

inline bool decode(const std::vector<uint8_t>& in, Append& a) {
    if (in.size() < kAppendFixedBytes) return false;
    const uint8_t* p = in.data();
    const size_t count = readU32BE(p + 44);
    if (count > kMaxBatchRecords ||
        in.size() != kAppendFixedBytes + count * sizeof(JournalEntry))
        return false;
    a.term           = readU64BE(p);
    a.previous       = {readU64BE(p + 8), readU64BE(p + 16)};
    a.commitIndex    = readU64BE(p + 24);
    a.durableIndex   = readU64BE(p + 32);
    a.previousDigest = readU32BE(p + 40);
    return decodeRecords(p + kAppendFixedBytes, count, a.records);
}

inline bool decode(const std::vector<uint8_t>& in, AppendReply& r) {
    if (in.size() != kAppendReplyBytes || readU32BE(in.data() + 24) > 1) return false;
    r = {readU64BE(in.data()), readU32BE(in.data() + 24) == 1,
         {readU64BE(in.data() + 8), readU64BE(in.data() + 16)}};
    return true;
}

inline bool decode(const std::vector<uint8_t>& in, CopyBegin& c) {
    if (in.size() != kCopyBeginBytes) return false;
    const auto at = [&](size_t i) { return readU64BE(in.data() + 8 * i); };
    c = {at(0), {at(1), at(2)}, {at(3), at(4)}, at(5), at(6)};
    return c.covered.index <= c.through.index && c.journalBytes >= sizeof(JournalFileHeader);
}

inline bool decode(const std::vector<uint8_t>& in, Ack& a) {
    if (in.size() != 16) return false;
    a = {readU64BE(in.data()), readU64BE(in.data() + 8)};
    return true;
}

// Bytes in, frames out. Bad is final: the stream cannot be framed again.
class FrameReader {
public:
    enum class Next : uint8_t { Ok, NeedMore, Bad };

    void feed(const uint8_t* data, size_t n) {
        if (at_ > 0 && at_ == buf_.size()) {
            buf_.clear();
            at_ = 0;
        }
        buf_.insert(buf_.end(), data, data + n);
    }

    Next next(Frame& out, std::string& err) {
        if (!bad_.empty()) {
            err = bad_;
            return Next::Bad;
        }
        const size_t have = buf_.size() - at_;
        if (have < kFrameHeaderBytes) return Next::NeedMore;
        const uint8_t* h = buf_.data() + at_;
        const auto bad = [&](std::string why) {
            err = bad_ = std::move(why);
            return Next::Bad;
        };
        if (readU32BE(h) != kMagic) return bad("the peer does not speak the replication protocol");
        if (readU16BE(h + 4) != kVersion)
            return bad("replication protocol version: here " + std::to_string(kVersion) +
                       ", there " + std::to_string(readU16BE(h + 4)));
        const uint16_t type = readU16BE(h + 6);
        const size_t   n    = readU32BE(h + 8);
        if (maxPayload(type) == 0) return bad("frame of unknown type " + std::to_string(type));
        if (n > maxPayload(type))
            return bad("frame of " + std::to_string(n) + " bytes, more than its type may have");
        if (have < kFrameHeaderBytes + n) return Next::NeedMore;
        if (readU32BE(h + 12) != frameCrc(h, h + kFrameHeaderBytes, n))
            return bad("a frame fails its CRC");
        out.type = static_cast<FrameType>(type);
        out.payload.assign(h + kFrameHeaderBytes, h + kFrameHeaderBytes + n);
        at_ += kFrameHeaderBytes + n;
        // Keep the buffer from growing behind a peer that is never caught up.
        if (at_ >= (1u << 20)) {
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(at_));
            at_ = 0;
        }
        return Next::Ok;
    }

    size_t buffered() const { return buf_.size() - at_; }

private:
    std::vector<uint8_t> buf_;
    size_t               at_{0};
    std::string          bad_;   // why the stream cannot be framed any more
};

}  // namespace OrderMatcher::repl
