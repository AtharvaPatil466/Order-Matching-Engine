// fuzz_replication_frames — what a peer on the replication port sends, through
// the frame reader and every payload decoder (include/ReplicationWire.h).
//
// The first byte says how to read the rest:
//   even  a byte stream, fed in chunks of (first byte / 2 + 1);
//   odd   a type byte and a payload, framed here with a right CRC, since a
//         fuzzer does not find a CRC-32C and would never reach the decoders.
// Findings: a sanitizer report; a decoded payload that does not encode back to
// the same bytes; a frame over its type's limit; or records that continue the
// log by Journal::continuesLog and do not by looking at them.

#include "ReplicationWire.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace OrderMatcher;
using namespace OrderMatcher::repl;

namespace {

void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "finding: %s\n", what);
    std::abort();
}

template <typename T, typename Encode>
bool roundTrip(const Frame& f, T& out, Encode encodeAgain) {
    if (!decode(f.payload, out)) return false;
    const std::vector<uint8_t> again = encodeAgain(out);
    require(std::equal(f.payload.begin(), f.payload.end(),
                       again.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes), again.end()),
            "a payload does not encode back to itself");
    return true;
}

// A Batch's records or an Append's.
template <typename Records>
void continues(const Records& b) {
    LogPosition at = b.previous;
    std::string err;
    if (Journal::continuesLog(at, b.term, b.records, err))
        require(at.index == b.previous.index + b.records.size(), "a gap was taken");
    else
        require(!err.empty() && at.index == b.previous.index, "refused without a reason");
}

void check(const Frame& f) {
    require(f.payload.size() <= maxPayload(static_cast<uint16_t>(f.type)), "an oversized frame");
    switch (f.type) {   // no default: a new type is a compile error under -Wswitch
    case FrameType::Hello:
    case FrameType::Join:
    case FrameType::VoteRequest:
    case FrameType::VoteGrant:
    case FrameType::Ask:
    case FrameType::Tell:
    case FrameType::TellBlank:
    case FrameType::Welcome: {
        Hello h;
        roundTrip(f, h, [&](const Hello& x) { return encode(f.type, x); });
        break;
    }
    case FrameType::Refuse: {
        Refuse r;
        roundTrip(f, r, [](const Refuse& x) { return encode(x); });
        break;
    }
    case FrameType::Ack: {
        Ack a;
        roundTrip(f, a, [](const Ack& x) { return encode(x); });
        break;
    }
    case FrameType::Batch: {
        Batch b;
        if (!roundTrip(f, b, [](const Batch& x) { return encode(x); })) break;
        continues(b);
        break;
    }
    case FrameType::Append: {
        Append a;
        if (roundTrip(f, a, [](const Append& x) { return encode(x); })) continues(a);
        break;
    }
    case FrameType::AppendReply: {
        AppendReply r;
        roundTrip(f, r, [](const AppendReply& x) { return encode(x); });
        break;
    }
    case FrameType::CopyBegin: {
        CopyBegin c;
        if (roundTrip(f, c, [](const CopyBegin& x) { return encode(x); }))
            require(c.covered.index <= c.through.index, "a copy that ends before its checkpoint");
        break;
    }
    case FrameType::CopyData:   // a file's bytes, and a count nobody reads: no decoder
    case FrameType::CopyAck:
        break;
    }
}

void drain(FrameReader& in) {
    Frame f;
    std::string err;
    for (;;) {
        const auto got = in.next(f, err);
        if (got == FrameReader::Next::Ok) {
            check(f);
            continue;
        }
        require(got == FrameReader::Next::NeedMore || !err.empty(), "refused without a reason");
        return;
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) return 0;
    const uint8_t how = *data++;
    --size;
    FrameReader in;
    if (how % 2 == 0) {
        const size_t chunk = how / 2 + 1u;
        for (size_t i = 0; i < size; i += chunk) {
            in.feed(data + i, std::min(chunk, size - i));
            drain(in);
        }
        return 0;
    }
    // 0 and 17 are no types.
    auto frame = newFrame(static_cast<FrameType>(data[0] % 18), size - 1);
    std::copy(data + 1, data + size, frame.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes));
    sealFrame(frame);
    in.feed(frame.data(), frame.size());
    drain(in);
    return 0;
}
