// Synthetic order flow -> matching thread -> SPSC rings -> JSON lines on stdout.
// Usage: lob_feed [orders_per_second=500] [total_orders=0 (unlimited)]
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <thread>

#include "order_book.hpp"

using namespace lob;

namespace {

constexpr std::size_t kEvents = 1U << 14;
constexpr std::size_t kDepth = 25;

struct Level { Price price; Qty qty; std::uint32_t count; };
struct Snapshot {
    SeqNum seq;  // last event reflected in this snapshot
    std::uint64_t dropped;
    std::uint32_t n_bids, n_asks;
    Level bids[kDepth], asks[kDepth];
};

using EventRing = SpscRingBuffer<MarketEvent, kEvents>;
using SnapRing = SpscRingBuffer<Snapshot, 4>;

struct FeedSink {
    EventRing& ring;
    SeqNum last_seq{0};
    std::uint64_t dropped{0};
    void on_event(const MarketEvent& e) noexcept {
        last_seq = e.seq;
        if (!ring.try_push(e)) ++dropped;
    }
};

void match_loop(EventRing& events, SnapRing& snaps, std::atomic<bool>& stop,
                std::atomic<bool>& done, unsigned long rate, unsigned long total) {
    using Clock = std::chrono::steady_clock;
    OrderBook<FeedSink> book({.min_price = 1, .max_price = 20'000, .max_orders = 1U << 16},
                             FeedSink{events});
    std::mt19937_64 rng{std::random_device{}()};
    const auto below = [&](std::uint64_t n) { return rng() % n; };
    const std::chrono::nanoseconds gap{1'000'000'000UL / rate};
    Price mid = 10'000;
    OrderId id = 0;
    auto next = Clock::now();
    auto next_snap = next;

    const auto snapshot = [&] {
        Snapshot s{};
        s.seq = book.sink().last_seq;
        s.dropped = book.sink().dropped;
        book.for_each_level(Side::Buy, kDepth, [&](Price p, Qty q, std::uint32_t c) {
            s.bids[s.n_bids++] = {p, q, c};
        });
        book.for_each_level(Side::Sell, kDepth, [&](Price p, Qty q, std::uint32_t c) {
            s.asks[s.n_asks++] = {p, q, c};
        });
        (void)snaps.try_push(s);  // a missed snapshot is replaced by the next one
    };

    while (!stop.load(std::memory_order_relaxed) && (total == 0 || id < total)) {
        std::this_thread::sleep_until(next += gap);
        if (below(20) == 0) mid += static_cast<Price>(below(3)) - 1;
        const Side side = below(2) ? Side::Buy : Side::Sell;
        const Price offset = static_cast<Price>(below(14)) - 2;
        ++id;
        book.submit({.id = id, .owner = 1 + below(50), .side = side,
                     .type = below(10) == 0 ? OrderType::IOC : OrderType::Limit,
                     .price = side == Side::Buy ? mid - offset : mid + offset,
                     .qty = 1 + below(100)});
        // Random cancels of recent ids keep the book from growing without bound.
        if (id > 1 && below(2) == 0) book.cancel(id - 1 - below(id < 400 ? id - 1 : 400));
        if (id > 2000) book.cancel(id - 2000);
        if (Clock::now() >= next_snap) {
            snapshot();
            next_snap += std::chrono::milliseconds(250);
        }
    }
    snapshot();
    done.store(true, std::memory_order_release);
}

void print_levels(const Level* levels, std::uint32_t n) {
    for (std::uint32_t i = 0; i < n; ++i)
        std::printf("%s[%" PRId64 ",%" PRIu64 ",%" PRIu32 "]", i ? "," : "", levels[i].price,
                    levels[i].qty, levels[i].count);
}

void print(const Snapshot& s) {
    std::printf("{\"t\":\"snap\",\"seq\":%" PRIu64 ",\"dropped\":%" PRIu64 ",\"bids\":[", s.seq,
                s.dropped);
    print_levels(s.bids, s.n_bids);
    std::printf("],\"asks\":[");
    print_levels(s.asks, s.n_asks);
    std::printf("]}\n");
}

void print(const MarketEvent& e) {
    const char side = e.side == Side::Buy ? 'B' : 'S';
    if (e.type == EventType::Trade)
        std::printf("{\"t\":\"trade\",\"seq\":%" PRIu64 ",\"px\":%" PRId64 ",\"qty\":%" PRIu64
                    ",\"side\":\"%c\"}\n", e.seq, e.price, e.qty, side);
    else
        std::printf("{\"t\":\"level\",\"seq\":%" PRIu64 ",\"px\":%" PRId64 ",\"qty\":%" PRIu64
                    ",\"n\":%" PRIu32 ",\"side\":\"%c\"}\n", e.seq, e.price, e.qty,
                    e.order_count, side);
}

}  // namespace

int main(int argc, char** argv) {
    unsigned long rate = argc > 1 ? std::strtoul(argv[1], nullptr, 10) : 500;
    const unsigned long total = argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 0;
    if (rate == 0) rate = 1;

    auto events = std::make_unique<EventRing>();
    auto snaps = std::make_unique<SnapRing>();
    std::atomic<bool> stop{false}, done{false};
    std::thread matcher(match_loop, std::ref(*events), std::ref(*snaps), std::ref(stop),
                        std::ref(done), rate, total);

    Snapshot snap{};
    MarketEvent e;
    bool pending = false;
    while (true) {
        const bool finished = done.load(std::memory_order_acquire);
        if (!pending) pending = snaps->try_pop(snap);
        bool idle = true;
        // Bounded batch so a busy producer cannot starve flushing.
        for (int i = 0; i < 1024 && events->try_pop(e); ++i) {
            idle = false;
            if (pending && e.seq > snap.seq) {  // emit the snapshot in sequence order
                print(snap);
                pending = false;
            }
            print(e);
        }
        if (idle && pending) {
            print(snap);
            pending = false;
        }
        if (std::fflush(stdout) != 0) break;  // reader went away
        if (idle) {
            if (finished && !pending) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    stop = true;
    matcher.join();
}
