#include <vector>

#include "hft/protocol.hpp"
#include "test_framework.hpp"

using namespace hft;
using namespace hft::proto;

TEST_CASE(protocol_wire_layout_is_big_endian) {
    Encoder enc;
    enc.add_order(0x0102030405060708LL, 0xAABBCCDDull, Side::Sell, 10'000, 300);
    const auto& b = enc.bytes();
    REQUIRE(b.size() == kAddSize);
    CHECK_EQ(int(b[0]), 0x00);  // length 40, big-endian
    CHECK_EQ(int(b[1]), 40);
    CHECK_EQ(b[2], 'A');
    CHECK_EQ(int(b[10]), 1);    // seq = 1 in the last byte
    CHECK_EQ(int(b[11]), 0x01); // timestamp MSB first
    CHECK_EQ(int(b[18]), 0x08);
    CHECK_EQ(int(b[19 + 4]), 0xAA);  // order id
    CHECK_EQ(b[19 + 8], 'S');
}

TEST_CASE(protocol_round_trip_all_types) {
    Encoder enc;
    enc.add_order(100, 1, Side::Buy, 9'999, 200);
    enc.cancel(200, 1);
    enc.market_order(300, 2, Side::Sell, 500);
    enc.reference(400, 1'000'025);  // 10000.25 ticks
    std::vector<MdEvent> got;
    Parser p;
    const auto st = p.parse(enc.bytes().data(), enc.bytes().size(), [&](const MdEvent& e) { got.push_back(e); });
    CHECK_EQ(st.messages, 4u);
    CHECK_EQ(st.gaps, 0u);
    CHECK_EQ(st.bytes, enc.bytes().size());
    REQUIRE(got.size() == 4);
    CHECK(got[3].type == MsgType::Reference);
    CHECK_EQ(got[3].price, 1'000'025);
    CHECK(got[0].type == MsgType::AddOrder);
    CHECK_EQ(got[0].price, 9'999);
    CHECK_EQ(got[0].qty, 200);
    CHECK(got[0].side == Side::Buy);
    CHECK(got[1].type == MsgType::Cancel);
    CHECK_EQ(got[1].id, 1u);
    CHECK_EQ(got[1].ts, 200);
    CHECK(got[2].type == MsgType::MarketOrder);
    CHECK(got[2].side == Side::Sell);
    CHECK_EQ(got[2].qty, 500);
    CHECK_EQ(got[2].seq, 3u);
}

TEST_CASE(protocol_detects_sequence_gaps) {
    Encoder enc;
    for (int i = 0; i < 6; ++i) enc.cancel(i, static_cast<OrderId>(i + 1));
    // Drop messages 3 and 4 (as if a UDP packet was lost).
    std::vector<std::uint8_t> lossy(enc.bytes().begin(), enc.bytes().begin() + 2 * kCancelSize);
    lossy.insert(lossy.end(), enc.bytes().begin() + 4 * kCancelSize, enc.bytes().end());
    Parser p;
    const auto st = p.parse(lossy.data(), lossy.size(), [](const MdEvent&) {});
    CHECK_EQ(st.messages, 4u);
    CHECK_EQ(st.gaps, 1u);
    CHECK_EQ(st.missing, 2u);
}

TEST_CASE(protocol_rejects_truncated_and_malformed) {
    Encoder enc;
    enc.add_order(1, 1, Side::Buy, 100, 100);
    enc.add_order(2, 2, Side::Buy, 100, 100);
    std::vector<std::uint8_t> buf = enc.bytes();
    buf.resize(buf.size() - 5);  // truncate the second message
    Parser p;
    auto st = p.parse(buf.data(), buf.size(), [](const MdEvent&) {});
    CHECK_EQ(st.messages, 1u);
    CHECK_EQ(st.malformed, 1u);

    std::vector<std::uint8_t> bad = enc.bytes();
    bad[2] = 'Z';  // unknown message type
    Parser p2;
    st = p2.parse(bad.data(), bad.size(), [](const MdEvent&) {});
    CHECK_EQ(st.messages, 0u);
    CHECK_EQ(st.malformed, 1u);
}
