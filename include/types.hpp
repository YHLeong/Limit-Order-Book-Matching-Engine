#pragma once

#include <cstddef>
#include <cstdint>

namespace lob {

using Price = std::int64_t;  // integer ticks
using Qty = std::uint64_t;
using OrderId = std::uint64_t;
using OwnerId = std::uint64_t;  // 0 = anonymous, exempt from STP
using Timestamp = std::uint64_t;
using SeqNum = std::uint64_t;

inline constexpr std::size_t kCacheLine = 64;
// With at most 2^31 live orders, a level's aggregate cannot overflow 64 bits.
inline constexpr Qty kMaxOrderQty = 0xFFFF'FFFFULL;

enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market, IOC, FOK };
enum class StpPolicy : std::uint8_t { None, CancelResting, CancelIncoming, CancelBoth };

enum class Status : std::uint8_t {
    Ok,
    InvalidQty,
    PriceOutOfRange,
    DuplicateId,
    UnknownId,
    FokNotFillable,
    PoolExhausted,       // fills stand; the unrested remainder is cancelled
    SelfTradePrevented,  // fills stand; the incoming remainder is cancelled
};

struct NewOrder {
    OrderId id{};
    OwnerId owner{};
    Side side{Side::Buy};
    OrderType type{OrderType::Limit};
    Price price{};  // ignored for Market
    Qty qty{};
    Timestamp ts{};
};

struct ExecReport {
    Status status{Status::Ok};
    Qty filled{};
    Qty resting{};
    Qty cancelled{};  // unfilled quantity of this request that did not rest
};

struct alignas(kCacheLine) Order {
    Order* prev{};
    Order* next{};  // FIFO link while live, free-list link while pooled
    OrderId id{};
    Qty qty{};      // remaining
    Price price{};
    OwnerId owner{};
    Timestamp ts{};  // time of last priority assignment
    Side side{Side::Buy};
};
static_assert(sizeof(Order) == kCacheLine);

enum class EventType : std::uint8_t { Trade, Level };

struct alignas(kCacheLine) MarketEvent {
    SeqNum seq{};  // gaps mean the consumer missed events
    Timestamp ts{};
    Price price{};
    Qty qty{};        // Trade: fill size. Level: new aggregate (0 = removed)
    OrderId maker{};  // Trade only
    OrderId taker{};  // Trade only
    std::uint32_t order_count{};  // Level only
    EventType type{EventType::Trade};
    Side side{Side::Buy};  // Trade: aggressor side. Level: book side
};
static_assert(sizeof(MarketEvent) == kCacheLine);

}  // namespace lob
