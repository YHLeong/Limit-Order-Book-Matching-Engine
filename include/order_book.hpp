#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

#include "object_pool.hpp"
#include "spsc_ring_buffer.hpp"
#include "types.hpp"

namespace lob {

namespace detail {

// Open addressing, linear probing, backward-shift deletion (no tombstones).
// Sized at >= 2x the order pool, so load factor stays <= 0.5 and it never fills.
class OrderIndex {
public:
    explicit OrderIndex(std::size_t max_orders)
        : slots_(std::bit_ceil(max_orders * 2)), mask_(slots_.size() - 1) {}

    [[nodiscard]] Order* find(OrderId id) const noexcept {
        for (std::size_t i = home(id); slots_[i].order; i = (i + 1) & mask_)
            if (slots_[i].id == id) return slots_[i].order;
        return nullptr;
    }

    // id must not already be present.
    void insert(OrderId id, Order* order) noexcept {
        std::size_t i = home(id);
        while (slots_[i].order) i = (i + 1) & mask_;
        slots_[i] = {id, order};
    }

    void erase(OrderId id) noexcept {
        std::size_t hole = home(id);
        for (;; hole = (hole + 1) & mask_) {
            if (!slots_[hole].order) return;
            if (slots_[hole].id == id) break;
        }
        for (std::size_t j = (hole + 1) & mask_; slots_[j].order; j = (j + 1) & mask_) {
            // Move j back if the hole lies on its probe path.
            if (((j - home(slots_[j].id)) & mask_) >= ((j - hole) & mask_)) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole].order = nullptr;
    }

private:
    struct Slot {
        OrderId id{};
        Order* order{};  // nullptr = empty, so every id value is usable
    };

    [[nodiscard]] std::size_t home(OrderId x) const noexcept {  // splitmix64 mix
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return static_cast<std::size_t>(x ^ (x >> 31)) & mask_;
    }

    std::vector<Slot> slots_;
    std::size_t mask_;
};

// Two-level occupancy bitmap: finds the next non-empty level without
// walking empty PriceLevel entries.
class LevelBitmap {
public:
    explicit LevelBitmap(std::int64_t n)
        : n_(n), l0_(static_cast<std::size_t>((n + 63) / 64)), l1_((l0_.size() + 63) / 64) {}

    void set(std::int64_t i) noexcept {
        l0_[u(i >> 6)] |= bit(i);
        l1_[u(i >> 12)] |= bit(i >> 6);
    }

    void clear(std::int64_t i) noexcept {
        if ((l0_[u(i >> 6)] &= ~bit(i)) == 0) l1_[u(i >> 12)] &= ~bit(i >> 6);
    }

    // Lowest set index >= i, or n if none.
    [[nodiscard]] std::int64_t next(std::int64_t i) const noexcept {
        if (i >= n_) return n_;
        std::size_t w = u(i >> 6);
        if (const auto bits = l0_[w] & (~0ULL << (i & 63)))
            return base(w) + std::countr_zero(bits);
        if (++w == l0_.size()) return n_;
        std::size_t s = w >> 6;
        std::uint64_t sum = l1_[s] & (~0ULL << (w & 63));
        while (!sum) {
            if (++s == l1_.size()) return n_;
            sum = l1_[s];
        }
        w = (s << 6) + u(std::countr_zero(sum));
        return base(w) + std::countr_zero(l0_[w]);
    }

    // Highest set index <= i, or -1 if none.
    [[nodiscard]] std::int64_t prev(std::int64_t i) const noexcept {
        if (i < 0) return -1;
        std::size_t w = u(i >> 6);
        if (const auto bits = l0_[w] & (~0ULL >> (63 - (i & 63))))
            return base(w) + 63 - std::countl_zero(bits);
        if (w == 0) return -1;
        --w;
        std::size_t s = w >> 6;
        std::uint64_t sum = l1_[s] & (~0ULL >> (63 - (w & 63)));
        while (!sum) {
            if (s == 0) return -1;
            sum = l1_[--s];
        }
        w = (s << 6) + u(63 - std::countl_zero(sum));
        return base(w) + 63 - std::countl_zero(l0_[w]);
    }

private:
    static std::size_t u(std::int64_t v) noexcept { return static_cast<std::size_t>(v); }
    static std::uint64_t bit(std::int64_t i) noexcept { return 1ULL << (i & 63); }
    static std::int64_t base(std::size_t w) noexcept { return static_cast<std::int64_t>(w) * 64; }

    std::int64_t n_;
    std::vector<std::uint64_t> l0_;
    std::vector<std::uint64_t> l1_;
};

}  // namespace detail

// Event sinks. on_event runs on the matching thread and must not block.
struct NullSink {
    void on_event(const MarketEvent&) noexcept {}
};

template <std::size_t Capacity>
struct RingSink {
    SpscRingBuffer<MarketEvent, Capacity>& ring;
    std::uint64_t dropped{0};

    void on_event(const MarketEvent& e) noexcept {
        if (!ring.try_push(e)) ++dropped;
    }
};

struct BookConfig {
    Price min_price{1};
    Price max_price{100'000};
    std::size_t max_orders{1U << 20};
    StpPolicy stp{StpPolicy::CancelIncoming};  // the aggressor's order is affected
};

// Single-writer book. All storage is allocated by the constructor.
// An id is unique among live orders; dead ids may be reused.
template <class Sink = NullSink>
class OrderBook {
public:
    explicit OrderBook(const BookConfig& cfg, Sink sink = Sink{})
        : cfg_(validated(cfg)),
          sink_(sink),
          n_(cfg.max_price - cfg.min_price + 1),
          best_ask_(n_),
          levels_(static_cast<std::size_t>(n_)),
          occupied_(n_),
          pool_(cfg.max_orders),
          index_(cfg.max_orders) {}

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    ExecReport submit(const NewOrder& o) noexcept {
        if (o.qty == 0 || o.qty > kMaxOrderQty) return reject(Status::InvalidQty, o.qty);
        if (o.type != OrderType::Market && !in_range(o.price))
            return reject(Status::PriceOutOfRange, o.qty);
        if (index_.find(o.id)) return reject(Status::DuplicateId, o.qty);
        // FOK is all-or-nothing by pre-check: a rejected FOK never mutates the book.
        if (o.type == OrderType::FOK && !can_fill(o))
            return reject(Status::FokNotFillable, o.qty);
        return execute(o);
    }

    Status cancel(OrderId id, Timestamp ts = 0) noexcept {
        Order* o = index_.find(id);
        if (!o) return Status::UnknownId;
        const Side side = o->side;
        const std::int64_t i = to_index(o->price);
        remove(o);
        emit_level(side, i, ts);
        return Status::Ok;
    }

    // new_qty is the new REMAINING quantity. A decrease at the same price keeps
    // priority. A price change or increase re-enters the order, which may trade.
    // A rejected modify leaves the original order untouched.
    ExecReport modify(OrderId id, Price new_price, Qty new_qty, Timestamp ts = 0) noexcept {
        Order* o = index_.find(id);
        if (!o) return reject(Status::UnknownId, 0);
        if (new_qty == 0 || new_qty > kMaxOrderQty) return reject(Status::InvalidQty, 0);
        if (!in_range(new_price)) return reject(Status::PriceOutOfRange, 0);

        const std::int64_t i = to_index(o->price);
        if (new_price == o->price && new_qty <= o->qty) {
            if (new_qty != o->qty) {
                level(i).total -= o->qty - new_qty;
                o->qty = new_qty;
                emit_level(o->side, i, ts);
            }
            return {Status::Ok, 0, new_qty, 0};
        }
        const NewOrder repl{id, o->owner, o->side, OrderType::Limit, new_price, new_qty, ts};
        remove(o);  // frees a pool slot, so the replacement can always rest
        emit_level(repl.side, i, ts);
        return execute(repl);
    }

    [[nodiscard]] std::optional<Price> best_bid() const noexcept {
        if (best_bid_ < 0) return std::nullopt;
        return to_price(best_bid_);
    }
    [[nodiscard]] std::optional<Price> best_ask() const noexcept {
        if (best_ask_ >= n_) return std::nullopt;
        return to_price(best_ask_);
    }
    [[nodiscard]] Qty qty_at(Price p) const noexcept {
        return in_range(p) ? level(to_index(p)).total : 0;
    }
    [[nodiscard]] std::uint32_t orders_at(Price p) const noexcept {
        return in_range(p) ? level(to_index(p)).count : 0;
    }
    [[nodiscard]] const Order* find(OrderId id) const noexcept { return index_.find(id); }
    [[nodiscard]] std::size_t open_orders() const noexcept { return pool_.in_use(); }
    [[nodiscard]] Sink& sink() noexcept { return sink_; }

    // Best-first depth walk: fn(price, total_qty, order_count). For snapshots.
    template <class Fn>
    void for_each_level(Side side, std::size_t depth, Fn&& fn) const {
        const bool buy = side == Side::Buy;
        std::int64_t i = buy ? best_bid_ : best_ask_;
        for (; depth > 0 && i >= 0 && i < n_; --depth) {
            fn(to_price(i), level(i).total, level(i).count);
            i = buy ? occupied_.prev(i - 1) : occupied_.next(i + 1);
        }
    }

private:
    // One array serves both sides: an uncrossed book has one side per price.
    struct alignas(32) PriceLevel {
        Order* head{};
        Order* tail{};
        Qty total{};
        std::uint32_t count{};
    };

    static const BookConfig& validated(const BookConfig& c) {
        constexpr std::uint64_t kMaxLevels = 1ULL << 26;
        if (c.max_price < c.min_price ||
            static_cast<std::uint64_t>(c.max_price) - static_cast<std::uint64_t>(c.min_price) >=
                kMaxLevels)
            throw std::invalid_argument("invalid price band");
        if (c.max_orders == 0 || c.max_orders > (1ULL << 31))
            throw std::invalid_argument("invalid max_orders");
        return c;
    }

    static ExecReport reject(Status s, Qty qty) noexcept { return {s, 0, 0, qty}; }

    [[nodiscard]] bool in_range(Price p) const noexcept {
        return p >= cfg_.min_price && p <= cfg_.max_price;
    }
    [[nodiscard]] std::int64_t to_index(Price p) const noexcept { return p - cfg_.min_price; }
    [[nodiscard]] Price to_price(std::int64_t i) const noexcept { return cfg_.min_price + i; }
    PriceLevel& level(std::int64_t i) noexcept { return levels_[static_cast<std::size_t>(i)]; }
    const PriceLevel& level(std::int64_t i) const noexcept {
        return levels_[static_cast<std::size_t>(i)];
    }

    // Worst index the taker may trade at.
    [[nodiscard]] std::int64_t limit_index(const NewOrder& o) const noexcept {
        if (o.type == OrderType::Market) return o.side == Side::Buy ? n_ - 1 : 0;
        return to_index(o.price);
    }

    [[nodiscard]] bool self_match(OwnerId taker, const Order& maker) const noexcept {
        return cfg_.stp != StpPolicy::None && taker != 0 && maker.owner == taker;
    }

    // Read-only dry run of match(). O(levels) without STP, O(orders) with it.
    [[nodiscard]] bool can_fill(const NewOrder& o) const noexcept {
        const bool buy = o.side == Side::Buy;
        const std::int64_t limit = limit_index(o);
        const bool check_stp = cfg_.stp != StpPolicy::None && o.owner != 0;
        Qty need = o.qty;
        std::int64_t i = buy ? best_ask_ : best_bid_;
        while (buy ? i <= limit : i >= limit) {  // sentinels always fail this test
            if (!check_stp) {
                if (level(i).total >= need) return true;
                need -= level(i).total;
            } else {
                for (const Order* m = level(i).head; m; m = m->next) {
                    if (self_match(o.owner, *m)) {
                        if (cfg_.stp == StpPolicy::CancelResting) continue;
                        return false;
                    }
                    if (m->qty >= need) return true;
                    need -= m->qty;
                }
            }
            i = buy ? occupied_.next(i + 1) : occupied_.prev(i - 1);
        }
        return false;
    }

    ExecReport execute(const NewOrder& o) noexcept {
        ExecReport r;
        Qty left = o.qty;
        const bool stopped = match(o, left);
        r.filled = o.qty - left;
        if (left == 0) return r;
        if (stopped) {
            r.status = Status::SelfTradePrevented;
        } else if (o.type == OrderType::Limit) {
            if (rest(o, left)) {
                r.resting = left;
                return r;
            }
            r.status = Status::PoolExhausted;
        }
        r.cancelled = left;
        return r;
    }

    // Sweeps the opposite side. Returns true if STP stopped the taker.
    bool match(const NewOrder& taker, Qty& left) noexcept {
        const bool buy = taker.side == Side::Buy;
        const Side maker_side = buy ? Side::Sell : Side::Buy;
        const std::int64_t limit = limit_index(taker);
        bool stopped = false;

        while (left && !stopped) {
            const std::int64_t i = buy ? best_ask_ : best_bid_;
            if (buy ? i > limit : i < limit) break;  // also covers an empty side
            PriceLevel& lv = level(i);
            const Qty before = lv.total;

            while (left && lv.head) {
                Order* maker = lv.head;
                if (self_match(taker.owner, *maker)) {
                    if (cfg_.stp != StpPolicy::CancelIncoming) remove(maker);
                    if (cfg_.stp == StpPolicy::CancelResting) continue;
                    stopped = true;
                    break;
                }
                const Qty fill = std::min(left, maker->qty);
                left -= fill;
                maker->qty -= fill;
                lv.total -= fill;
                emit({.ts = taker.ts, .price = to_price(i), .qty = fill, .maker = maker->id,
                      .taker = taker.id, .type = EventType::Trade, .side = taker.side});
                if (maker->qty == 0) remove(maker);
#if defined(__GNUC__)
                if (lv.head) __builtin_prefetch(lv.head->next);
#endif
            }
            if (lv.total != before) emit_level(maker_side, i, taker.ts);
        }
        return stopped;
    }

    bool rest(const NewOrder& in, Qty qty) noexcept {
        Order* o = pool_.acquire();
        if (!o) return false;
        const std::int64_t i = to_index(in.price);
        PriceLevel& lv = level(i);
        o->id = in.id;
        o->qty = qty;
        o->price = in.price;
        o->owner = in.owner;
        o->ts = in.ts;
        o->side = in.side;
        o->prev = lv.tail;
        if (lv.tail) {
            lv.tail->next = o;
        } else {
            lv.head = o;
            occupied_.set(i);
        }
        lv.tail = o;
        lv.total += qty;
        ++lv.count;
        if (in.side == Side::Buy)
            best_bid_ = std::max(best_bid_, i);
        else
            best_ask_ = std::min(best_ask_, i);
        index_.insert(in.id, o);
        return true;
    }

    // Unlinks, de-indexes and frees. Emits nothing.
    void remove(Order* o) noexcept {
        const std::int64_t i = to_index(o->price);
        PriceLevel& lv = level(i);
        (o->prev ? o->prev->next : lv.head) = o->next;
        (o->next ? o->next->prev : lv.tail) = o->prev;
        lv.total -= o->qty;
        --lv.count;
        if (!lv.head) {
            occupied_.clear(i);
            if (i == best_bid_)
                best_bid_ = occupied_.prev(i - 1);
            else if (i == best_ask_)
                best_ask_ = occupied_.next(i + 1);
        }
        index_.erase(o->id);
        pool_.release(o);
    }

    void emit_level(Side side, std::int64_t i, Timestamp ts) noexcept {
        emit({.ts = ts, .price = to_price(i), .qty = level(i).total,
              .order_count = level(i).count, .type = EventType::Level, .side = side});
    }

    void emit(MarketEvent&& e) noexcept {
        e.seq = ++seq_;
        sink_.on_event(e);
    }

    BookConfig cfg_;
    Sink sink_;
    std::int64_t n_;
    std::int64_t best_bid_{-1};  // -1 = no bids
    std::int64_t best_ask_;      // n_ = no asks
    SeqNum seq_{0};
    std::vector<PriceLevel> levels_;
    detail::LevelBitmap occupied_;
    ObjectPool<Order> pool_;
    detail::OrderIndex index_;
};

}  // namespace lob
