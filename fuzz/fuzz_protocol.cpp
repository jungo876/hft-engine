// libFuzzer target for the binary feed handler (hft::proto).
//
// Market data arrives from the network, so the parser must survive any byte string.
// Properties checked on every input (ASan/UBSan catch memory errors and UB on top):
//   1. Raw bytes: parsing never reads past the buffer, never reports more bytes
//      consumed than it was given, and counts exactly the events it delivered.
//   2. Round trip: events derived from the input, encoded and parsed back, come out
//      identical, with contiguous sequence numbers, no gaps and nothing malformed.
#include <cstdint>
#include <cstring>
#include <vector>

#include "hft/protocol.hpp"

using namespace hft;
using namespace hft::proto;

namespace {
inline void check(bool ok) {
    if (!ok) __builtin_trap();
}

template <typename T>
T take(const std::uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // 1. Arbitrary bytes straight into the parser.
    {
        Parser parser;
        std::uint64_t delivered = 0;
        const ParseStats st = parser.parse(data, size, [&](const MdEvent&) { ++delivered; });
        check(st.bytes <= size);
        check(st.messages == delivered);
        check(st.malformed <= 1);  // the parser stops at the first bad message
    }

    // 2. Round trip: 22 input bytes describe one event.
    constexpr std::size_t kRecord = 22;
    std::vector<MdEvent> sent;
    Encoder enc;
    for (std::size_t off = 0; off + kRecord <= size; off += kRecord) {
        const std::uint8_t* r = data + off;
        MdEvent e;  // fields the wire format doesn't carry keep their defaults, as on decode
        e.ts = take<Timestamp>(r + 2);
        const std::uint64_t word = take<std::uint64_t>(r + 10);
        const Qty qty = take<std::uint32_t>(r + 18);  // the wire carries 32-bit quantities
        switch (r[0] % 4) {
            case 0:
                e.type = MsgType::AddOrder;
                e.id = word;
                e.side = (r[1] & 1) ? Side::Buy : Side::Sell;
                e.qty = qty;
                e.price = static_cast<Price>(take<std::uint64_t>(r + 2) ^ word);
                break;
            case 1:
                e.type = MsgType::Cancel;
                e.id = word;
                break;
            case 2:
                e.type = MsgType::MarketOrder;
                e.id = word;
                e.side = (r[1] & 1) ? Side::Buy : Side::Sell;
                e.qty = qty;
                break;
            default:
                e.type = MsgType::Reference;
                e.price = static_cast<Price>(word);
                break;
        }
        enc.encode(e);
        sent.push_back(e);
    }

    std::vector<MdEvent> got;
    Parser parser;
    const ParseStats st = parser.parse(enc.bytes().data(), enc.bytes().size(),
                                       [&](const MdEvent& e) { got.push_back(e); });
    check(st.malformed == 0 && st.gaps == 0 && st.bytes == enc.bytes().size());
    check(got.size() == sent.size());
    for (std::size_t i = 0; i < got.size(); ++i) {
        const MdEvent& a = sent[i];
        const MdEvent& b = got[i];
        check(b.seq == i + 1);
        check(a.type == b.type && a.ts == b.ts && a.id == b.id && a.price == b.price && a.qty == b.qty &&
              a.side == b.side);
    }
    return 0;
}
