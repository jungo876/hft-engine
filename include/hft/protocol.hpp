// Binary market-data protocol, modelled on NASDAQ TotalView-ITCH 5.0.
//
// Like ITCH: fixed-layout messages, network byte order (big-endian), a
// one-byte message type, and per-message sequence numbers so a feed handler
// can detect packet loss (gaps) and request retransmission.
//
// Wire layout (all integers big-endian, no padding):
//
//   Header (19 bytes)
//     u16  length      total message length in bytes, including the header
//     u8   type        'A' add order | 'X' cancel | 'M' market order
//     u64  seq         monotonically increasing from 1
//     u64  ts_ns       exchange timestamp, nanoseconds
//
//   'A' AddOrder     +21 = 40 bytes : u64 order_id, u8 side('B'/'S'), u32 qty, i64 price
//   'X' Cancel       + 8 = 27 bytes : u64 order_id
//   'M' MarketOrder  +13 = 32 bytes : u64 order_id, u8 side('B'/'S'), u32 qty
//   'R' Reference    + 8 = 27 bytes : i64 price in 1/100 tick — a correlated
//                                     "lead" instrument (think ES futures
//                                     leading SPY), the classic lead-lag signal
//
// Decoding never casts the byte buffer to a struct pointer (that would be an
// alignment + strict-aliasing violation); it memcpy's each field, which
// compilers lower to a single load + bswap instruction.
#pragma once

#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "hft/types.hpp"

#if defined(_MSC_VER)
#include <stdlib.h>
#endif

namespace hft::proto {

enum class MsgType : std::uint8_t { AddOrder = 'A', Cancel = 'X', MarketOrder = 'M', Reference = 'R' };

inline constexpr std::size_t kHeaderSize = 19;
inline constexpr std::size_t kAddSize = 40;
inline constexpr std::size_t kCancelSize = 27;
inline constexpr std::size_t kMarketSize = 32;
inline constexpr std::size_t kRefSize = 27;
inline constexpr double kRefScale = 100.0;  // reference price units per tick

/// Decoded, host-order event: the uniform internal representation that the
/// rest of the system consumes (and that is pushed through the SPSC queue).
struct MdEvent {
    Timestamp ts = 0;
    std::uint64_t seq = 0;
    OrderId id = 0;
    Price price = 0;
    Qty qty = 0;
    MsgType type = MsgType::AddOrder;
    Side side = Side::Buy;
};

// --------------------------------------------------------------- byte order

inline std::uint16_t bswap(std::uint16_t v) noexcept {
#if defined(_MSC_VER)
    return _byteswap_ushort(v);
#else
    return __builtin_bswap16(v);
#endif
}
inline std::uint32_t bswap(std::uint32_t v) noexcept {
#if defined(_MSC_VER)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}
inline std::uint64_t bswap(std::uint64_t v) noexcept {
#if defined(_MSC_VER)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
}

template <typename T>
[[nodiscard]] inline T load_be(const std::uint8_t* p) noexcept {
    static_assert(std::is_unsigned_v<T>);
    T v;
    std::memcpy(&v, p, sizeof(T));
    if constexpr (sizeof(T) == 1) return v;
    else return bswap(v);  // assumes little-endian host (x86-64, ARM64)
}

template <typename T>
inline void store_be(std::uint8_t* p, T v) noexcept {
    static_assert(std::is_unsigned_v<T>);
    if constexpr (sizeof(T) > 1) v = bswap(v);
    std::memcpy(p, &v, sizeof(T));
}

// ----------------------------------------------------------------- encoding

class Encoder {
public:
    void add_order(Timestamp ts, OrderId id, Side side, Price price, Qty qty) {
        std::uint8_t* p = grow(kAddSize, MsgType::AddOrder, ts);
        store_be<std::uint64_t>(p, id);
        p[8] = side == Side::Buy ? 'B' : 'S';
        store_be<std::uint32_t>(p + 9, static_cast<std::uint32_t>(qty));
        store_be<std::uint64_t>(p + 13, static_cast<std::uint64_t>(price));
    }
    void cancel(Timestamp ts, OrderId id) {
        std::uint8_t* p = grow(kCancelSize, MsgType::Cancel, ts);
        store_be<std::uint64_t>(p, id);
    }
    void market_order(Timestamp ts, OrderId id, Side side, Qty qty) {
        std::uint8_t* p = grow(kMarketSize, MsgType::MarketOrder, ts);
        store_be<std::uint64_t>(p, id);
        p[8] = side == Side::Buy ? 'B' : 'S';
        store_be<std::uint32_t>(p + 9, static_cast<std::uint32_t>(qty));
    }
    void reference(Timestamp ts, Price price_e2) {
        std::uint8_t* p = grow(kRefSize, MsgType::Reference, ts);
        store_be<std::uint64_t>(p, static_cast<std::uint64_t>(price_e2));
    }
    void encode(const MdEvent& e) {
        switch (e.type) {
            case MsgType::AddOrder: add_order(e.ts, e.id, e.side, e.price, e.qty); break;
            case MsgType::Cancel: cancel(e.ts, e.id); break;
            case MsgType::MarketOrder: market_order(e.ts, e.id, e.side, e.qty); break;
            case MsgType::Reference: reference(e.ts, e.price); break;
        }
    }

    [[nodiscard]] const std::vector<std::uint8_t>& bytes() const noexcept { return buf_; }
    [[nodiscard]] std::uint64_t messages() const noexcept { return seq_; }

    void write_file(const std::string& path) const {
        std::ofstream out(path, std::ios::binary);
        if (!out) throw std::runtime_error("cannot open " + path);
        out.write(reinterpret_cast<const char*>(buf_.data()),
                  static_cast<std::streamsize>(buf_.size()));
    }

private:
    // Appends a header and returns a pointer to the body.
    std::uint8_t* grow(std::size_t len, MsgType type, Timestamp ts) {
        const std::size_t off = buf_.size();
        buf_.resize(off + len);
        std::uint8_t* p = buf_.data() + off;
        store_be<std::uint16_t>(p, static_cast<std::uint16_t>(len));
        p[2] = static_cast<std::uint8_t>(type);
        store_be<std::uint64_t>(p + 3, ++seq_);
        store_be<std::uint64_t>(p + 11, static_cast<std::uint64_t>(ts));
        return p + kHeaderSize;
    }

    std::vector<std::uint8_t> buf_;
    std::uint64_t seq_ = 0;
};

// ----------------------------------------------------------------- decoding

struct ParseStats {
    std::uint64_t messages = 0;
    std::uint64_t gaps = 0;          // sequence gaps detected
    std::uint64_t missing = 0;       // messages lost inside those gaps
    std::uint64_t malformed = 0;
    std::uint64_t bytes = 0;
};

/// Streaming parser. `on_event(const MdEvent&)` is called for every message.
/// Stops at the first truncated / malformed message.
class Parser {
public:
    template <typename OnEvent>
    ParseStats parse(const std::uint8_t* data, std::size_t size, OnEvent&& on_event) {
        ParseStats st;
        std::size_t off = 0;
        while (off + kHeaderSize <= size) {
            MdEvent ev;
            const std::size_t len = decode_one(data + off, size - off, ev);
            if (len == 0) {
                ++st.malformed;
                break;
            }
            if (ev.seq != expected_seq_) {
                if (ev.seq > expected_seq_) {
                    ++st.gaps;
                    st.missing += ev.seq - expected_seq_;
                }
                // ev.seq < expected => duplicate / replay: a real handler would drop it.
            }
            expected_seq_ = ev.seq + 1;
            on_event(ev);
            ++st.messages;
            off += len;
        }
        st.bytes = off;
        return st;
    }

    /// Decodes one message; returns its length, or 0 if truncated/malformed.
    static std::size_t decode_one(const std::uint8_t* p, std::size_t avail, MdEvent& ev) noexcept {
        if (avail < kHeaderSize) return 0;
        const std::size_t len = load_be<std::uint16_t>(p);
        if (len < kHeaderSize || len > avail) return 0;
        ev.seq = load_be<std::uint64_t>(p + 3);
        ev.ts = static_cast<Timestamp>(load_be<std::uint64_t>(p + 11));
        const std::uint8_t* b = p + kHeaderSize;
        switch (static_cast<MsgType>(p[2])) {
            case MsgType::AddOrder:
                if (len != kAddSize) return 0;
                ev.type = MsgType::AddOrder;
                ev.id = load_be<std::uint64_t>(b);
                ev.side = b[8] == 'B' ? Side::Buy : Side::Sell;
                ev.qty = load_be<std::uint32_t>(b + 9);
                ev.price = static_cast<Price>(load_be<std::uint64_t>(b + 13));
                return len;
            case MsgType::Cancel:
                if (len != kCancelSize) return 0;
                ev.type = MsgType::Cancel;
                ev.id = load_be<std::uint64_t>(b);
                ev.price = 0;
                ev.qty = 0;
                return len;
            case MsgType::MarketOrder:
                if (len != kMarketSize) return 0;
                ev.type = MsgType::MarketOrder;
                ev.id = load_be<std::uint64_t>(b);
                ev.side = b[8] == 'B' ? Side::Buy : Side::Sell;
                ev.qty = load_be<std::uint32_t>(b + 9);
                ev.price = 0;
                return len;
            case MsgType::Reference:
                if (len != kRefSize) return 0;
                ev.type = MsgType::Reference;
                ev.id = 0;
                ev.qty = 0;
                ev.price = static_cast<Price>(load_be<std::uint64_t>(b));
                return len;
        }
        return 0;
    }

    void reset(std::uint64_t next_seq = 1) noexcept { expected_seq_ = next_seq; }

private:
    std::uint64_t expected_seq_ = 1;
};

inline std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error("cannot open " + path);
    const auto size = static_cast<std::size_t>(in.tellg());
    std::vector<std::uint8_t> buf(size);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(size));
    return buf;
}

inline std::vector<MdEvent> load_events(const std::string& path, ParseStats* stats = nullptr) {
    const auto bytes = read_file(path);
    std::vector<MdEvent> events;
    events.reserve(bytes.size() / kCancelSize);
    Parser parser;
    const auto st = parser.parse(bytes.data(), bytes.size(),
                                 [&](const MdEvent& e) { events.push_back(e); });
    if (stats) *stats = st;
    return events;
}

}  // namespace hft::proto
