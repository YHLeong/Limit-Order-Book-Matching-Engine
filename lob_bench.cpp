// Usage: lob_bench [events=2000000] [seed=42]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>
#include <vector>

#include "order_book.hpp"

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

using namespace lob;

// Counts scalar/array heap allocations to check the zero-allocation claim.
// Over-aligned forms are not replaced; the hot path holds no allocating types.
static std::atomic<std::uint64_t> g_allocs{0};
void* operator new(std::size_t n) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

inline std::uint64_t ticks() noexcept {
#if defined(__x86_64__)
    _mm_lfence();
    const auto t = __rdtsc();
    _mm_lfence();
    return t;
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

double ns_per_tick() {
    using Clock = std::chrono::steady_clock;
    const auto c0 = Clock::now();
    const auto t0 = ticks();
    while (Clock::now() - c0 < std::chrono::milliseconds(200)) {}
    const auto t1 = ticks();
    return std::chrono::duration<double, std::nano>(Clock::now() - c0).count() /
           static_cast<double>(t1 - t0);
}

struct SplitMix64 {
    std::uint64_t s;
    std::uint64_t operator()() noexcept {
        std::uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) noexcept { return (*this)() % n; }
};

enum class Op : std::uint8_t { Submit, Cancel, Modify };
struct Event {
    Op op;
    NewOrder order;
};

constexpr BookConfig kConfig{.min_price = 1, .max_price = 100'000, .max_orders = 1U << 20};
constexpr std::size_t kWarmup = 200'000;

template <class Book>
Qty apply(Book& book, const Event& e) noexcept {
    switch (e.op) {
        case Op::Submit: return book.submit(e.order).filled;
        case Op::Cancel: return book.cancel(e.order.id) == Status::Ok;
        case Op::Modify: return book.modify(e.order.id, e.order.price, e.order.qty).filled;
    }
    return 0;
}

// A shadow book picks live targets, so cancels/modifies are not mostly misses.
std::vector<Event> generate(std::size_t n, std::uint64_t seed) {
    SplitMix64 rng{seed};
    auto shadow = std::make_unique<OrderBook<>>(kConfig);
    std::vector<Event> events;
    events.reserve(n);
    std::vector<OrderId> live;
    OrderId next_id = 1;
    Price mid = 50'000;

    while (events.size() < n) {
        if (rng.below(64) == 0) mid += static_cast<Price>(rng.below(3)) - 1;
        const auto roll = rng.below(100);
        const Side side = rng.below(2) ? Side::Buy : Side::Sell;
        const Price away = static_cast<Price>(rng.below(50));
        Event e{Op::Submit, {.id = 0, .owner = 1 + rng.below(1000), .side = side,
                             .price = 0, .qty = 1 + rng.below(100)}};

        if (roll >= 45 && roll < 92 && !live.empty()) {
            const auto k = rng.below(live.size());
            const Order* o = shadow->find(live[k]);
            if (!o) {  // already filled or cancelled
                live[k] = live.back();
                live.pop_back();
                continue;
            }
            e.op = roll < 80 ? Op::Cancel : Op::Modify;
            e.order.id = o->id;
            e.order.price = rng.below(2) ? o->price : o->price + static_cast<Price>(rng.below(5)) - 2;
        } else {
            e.order.id = next_id++;
            // Passive by default; offsets of -2..-1 cross the mid.
            const Price offset = away - 2;
            e.order.price = side == Side::Buy ? mid - offset : mid + offset;
            if (roll >= 92) {
                e.order.type = roll < 95 ? OrderType::Market
                               : roll < 98 ? OrderType::IOC : OrderType::FOK;
                e.order.price = side == Side::Buy ? mid + 3 : mid - 3;
            } else {
                live.push_back(e.order.id);
            }
        }
        apply(*shadow, e);
        events.push_back(e);
    }
    return events;
}

template <class Book>
void run(const char* name, const std::vector<Event>& events, Book& thr, Book& lat,
         double scale) {
    const std::size_t measured = events.size() - kWarmup;
    std::vector<std::uint64_t> samples(measured);
    Qty check_a = 0, check_b = 0;

    // Pass 1: throughput, no per-op timer.
    for (std::size_t i = 0; i < kWarmup; ++i) check_a += apply(thr, events[i]);
    const auto allocs0 = g_allocs.load();
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = kWarmup; i < events.size(); ++i) check_a += apply(thr, events[i]);
    const std::chrono::duration<double> secs = std::chrono::steady_clock::now() - start;
    const auto allocs = g_allocs.load() - allocs0;

    // Pass 2: per-op latency on a fresh book.
    for (std::size_t i = 0; i < kWarmup; ++i) check_b += apply(lat, events[i]);
    for (std::size_t i = 0; i < measured; ++i) {
        const auto t0 = ticks();
        check_b += apply(lat, events[kWarmup + i]);
        samples[i] = ticks() - t0;
    }

    std::sort(samples.begin(), samples.end());
    const auto pct = [&](double p) {
        const auto k = static_cast<std::size_t>(p * static_cast<double>(measured - 1));
        return static_cast<double>(samples[k]) * scale;
    };
    std::printf("\n[%s]\n  throughput  %.2f M events/s\n", name,
                static_cast<double>(measured) / secs.count() / 1e6);
    std::printf("  latency ns  p50 %.0f  p95 %.0f  p99 %.0f  p99.9 %.0f  max %.0f\n",
                pct(0.50), pct(0.95), pct(0.99), pct(0.999), pct(1.0));
    std::printf("  hot-path allocations %llu, open orders %zu, deterministic %s\n",
                static_cast<unsigned long long>(allocs), lat.open_orders(),
                check_a == check_b ? "yes" : "NO");
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2'000'000;
    const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 42;
    if (n <= kWarmup) {
        std::fprintf(stderr, "events must exceed %zu\n", kWarmup);
        return 1;
    }
    const auto events = generate(n, seed);
    const double scale = ns_per_tick();

    std::uint64_t floor = ~0ULL;
    for (int i = 0; i < 10'000; ++i) {
        const auto t0 = ticks();
        floor = std::min(floor, ticks() - t0);
    }
    std::printf("events %zu (+%zu warm-up), seed %llu, timer overhead ~%.0f ns (included)\n",
                n - kWarmup, kWarmup, static_cast<unsigned long long>(seed),
                static_cast<double>(floor) * scale);

    {
        auto a = std::make_unique<OrderBook<>>(kConfig);
        auto b = std::make_unique<OrderBook<>>(kConfig);
        run("engine only", events, *a, *b, scale);
    }
    {
        constexpr std::size_t kRing = 1U << 16;
        using Ring = SpscRingBuffer<MarketEvent, kRing>;
        auto ra = std::make_unique<Ring>();
        auto rb = std::make_unique<Ring>();
        auto a = std::make_unique<OrderBook<RingSink<kRing>>>(kConfig, RingSink<kRing>{*ra});
        auto b = std::make_unique<OrderBook<RingSink<kRing>>>(kConfig, RingSink<kRing>{*rb});
        std::atomic<bool> stop{false};
        std::thread consumer([&] {
            MarketEvent e;
            while (!stop.load(std::memory_order_relaxed)) {
                while (ra->try_pop(e)) {}
                while (rb->try_pop(e)) {}
            }
        });
        run("engine + SPSC feed", events, *a, *b, scale);
        stop = true;
        consumer.join();
        std::printf("  dropped events %llu / %llu\n",
                    static_cast<unsigned long long>(a->sink().dropped),
                    static_cast<unsigned long long>(b->sink().dropped));
    }
}
