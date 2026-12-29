#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

#include "order_book.hpp"

using namespace lob;

static std::atomic<std::size_t> g_allocs{0};
void* operator new(std::size_t n) {
    ++g_allocs;
    if (void* p = std::malloc(n)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

struct Capture {
    std::vector<MarketEvent>* out;
    void on_event(const MarketEvent& e) noexcept { out->push_back(e); }
};

struct Fixture {
    std::vector<MarketEvent> events;
    OrderBook<Capture> book;
    explicit Fixture(StpPolicy stp = StpPolicy::CancelIncoming, std::size_t pool = 64)
        : book({.min_price = 1, .max_price = 1000, .max_orders = pool, .stp = stp},
               Capture{&events}) {}

    ExecReport add(OrderId id, Side s, Price p, Qty q, OwnerId owner = 0,
                   OrderType t = OrderType::Limit) {
        return book.submit({.id = id, .owner = owner, .side = s, .type = t, .price = p, .qty = q});
    }
    std::vector<OrderId> makers() const {
        std::vector<OrderId> ids;
        for (const auto& e : events)
            if (e.type == EventType::Trade) ids.push_back(e.maker);
        return ids;
    }
};

using Ids = std::vector<OrderId>;
constexpr auto Buy = Side::Buy;
constexpr auto Sell = Side::Sell;

}  // namespace

TEST_CASE("price then time priority on both sides") {
    for (const Side maker : {Buy, Sell}) {
        Fixture f;
        const Price better = maker == Sell ? 100 : 102;
        f.add(1, maker, 101, 5);
        f.add(2, maker, better, 5);
        f.add(3, maker, better, 5);
        const auto r = f.add(9, maker == Sell ? Buy : Sell, 101, 15);
        CHECK(r.filled == 15);
        CHECK(f.makers() == Ids{2, 3, 1});
        CHECK(f.book.open_orders() == 0);
    }
}

TEST_CASE("multi-level sweep stops at the limit and rests the remainder") {
    Fixture f;
    f.add(1, Sell, 100, 10);
    f.add(2, Sell, 101, 10);
    f.add(3, Sell, 105, 10);
    const auto r = f.add(4, Buy, 102, 35);
    CHECK(r.filled == 20);
    CHECK(r.resting == 15);
    CHECK(f.book.best_bid() == 102);
    CHECK(f.book.best_ask() == 105);
}

TEST_CASE("market and IOC never rest") {
    Fixture f;
    auto r = f.add(1, Buy, 0, 10, 0, OrderType::Market);  // empty book, price ignored
    CHECK(r.status == Status::Ok);
    CHECK(r.cancelled == 10);
    CHECK(f.events.empty());

    f.add(2, Sell, 100, 4);
    f.add(3, Sell, 900, 4);
    r = f.add(4, Buy, 100, 10, 0, OrderType::IOC);
    CHECK(r.filled == 4);
    CHECK(r.cancelled == 6);
    r = f.add(5, Buy, 0, 10, 0, OrderType::Market);
    CHECK(r.filled == 4);
    CHECK(r.cancelled == 6);
    CHECK(f.book.open_orders() == 0);
    CHECK_FALSE(f.book.best_bid());
    CHECK_FALSE(f.book.best_ask());
}

TEST_CASE("FOK is all or nothing and a failure leaves the book untouched") {
    Fixture f;
    f.add(1, Sell, 100, 5);
    f.add(2, Sell, 101, 5);
    f.add(3, Sell, 103, 5);
    const auto seen = f.events.size();
    const auto r = f.add(4, Buy, 101, 11, 0, OrderType::FOK);
    CHECK(r.status == Status::FokNotFillable);
    CHECK(f.events.size() == seen);
    CHECK(f.book.open_orders() == 3);
    CHECK(f.book.qty_at(100) == 5);
    CHECK(f.add(5, Buy, 101, 10, 0, OrderType::FOK).filled == 10);
    CHECK(f.book.best_ask() == 103);
}

TEST_CASE("FOK accounts for self-trade prevention") {
    for (const auto policy :
         {StpPolicy::CancelResting, StpPolicy::CancelIncoming, StpPolicy::CancelBoth}) {
        Fixture f(policy);
        f.add(1, Sell, 100, 5, 2);
        f.add(2, Sell, 100, 5, 1);  // own order in the middle of the queue
        f.add(3, Sell, 101, 5, 2);
        const auto seen = f.events.size();
        CHECK(f.add(4, Buy, 101, 11, 1, OrderType::FOK).status == Status::FokNotFillable);
        CHECK(f.events.size() == seen);
        const auto r = f.add(5, Buy, 101, 10, 1, OrderType::FOK);
        if (policy == StpPolicy::CancelResting) {
            CHECK(r.filled == 10);
            CHECK_FALSE(f.book.find(2));
        } else {
            CHECK(r.status == Status::FokNotFillable);
            CHECK(f.book.open_orders() == 3);
        }
    }
}

TEST_CASE("self-trade prevention policies") {
    struct Case { StpPolicy policy; Qty filled, resting; bool own_survives; Status status; };
    const Case cases[] = {
        {StpPolicy::None, 8, 0, false, Status::Ok},
        {StpPolicy::CancelResting, 5, 3, false, Status::Ok},
        {StpPolicy::CancelIncoming, 0, 0, true, Status::SelfTradePrevented},
        {StpPolicy::CancelBoth, 0, 0, false, Status::SelfTradePrevented},
    };
    for (const auto& c : cases) {
        Fixture f(c.policy);
        f.add(1, Sell, 100, 5, 7);
        f.add(2, Sell, 100, 5, 8);
        const auto r = f.add(3, Buy, 100, 8, 7);
        CHECK(r.status == c.status);
        CHECK(r.filled == c.filled);
        CHECK(r.resting == c.resting);
        CHECK((f.book.find(1) != nullptr) == c.own_survives);
    }
    Fixture anon;  // owner 0 is exempt
    anon.add(1, Sell, 100, 5);
    CHECK(anon.add(2, Buy, 100, 5).filled == 5);
}

TEST_CASE("cancel: head, middle, tail, stale and unknown ids") {
    Fixture f;
    for (OrderId id = 1; id <= 5; ++id) f.add(id, Buy, 100, id);
    CHECK(f.book.cancel(1) == Status::Ok);
    CHECK(f.book.cancel(3) == Status::Ok);
    CHECK(f.book.cancel(5) == Status::Ok);
    CHECK(f.book.cancel(3) == Status::UnknownId);
    CHECK(f.book.cancel(99) == Status::UnknownId);
    CHECK(f.book.qty_at(100) == 6);
    CHECK(f.book.orders_at(100) == 2);
    f.add(10, Sell, 100, 6);
    CHECK(f.makers() == Ids{2, 4});
    CHECK(f.book.cancel(2) == Status::UnknownId);  // filled is stale
    CHECK(f.book.modify(2, 100, 1).status == Status::UnknownId);
}

TEST_CASE("duplicate ids are rejected while live and reusable afterwards") {
    Fixture f;
    f.add(0, Buy, 100, 1);  // 0 is a valid id
    CHECK(f.add(0, Buy, 101, 1).status == Status::DuplicateId);
    CHECK(f.book.cancel(0) == Status::Ok);
    CHECK(f.add(0, Buy, 101, 1).status == Status::Ok);
}

TEST_CASE("modify priority rules") {
    Fixture f;
    f.add(1, Buy, 100, 10);
    f.add(2, Buy, 100, 10);

    SECTION("decrease keeps priority") {
        CHECK(f.book.modify(1, 100, 4).resting == 4);
        CHECK(f.book.qty_at(100) == 14);
        f.add(3, Sell, 100, 1);
        CHECK(f.makers() == Ids{1});
    }
    SECTION("increase loses priority") {
        f.book.modify(1, 100, 11);
        f.add(3, Sell, 100, 1);
        CHECK(f.makers() == Ids{2});
    }
    SECTION("price change moves to the back of the new level") {
        f.add(3, Buy, 101, 1);
        f.book.modify(1, 101, 10);
        CHECK(f.book.best_bid() == 101);
        f.add(4, Sell, 101, 2);
        CHECK(f.makers() == Ids{3, 1});
    }
    SECTION("repricing through the spread trades") {
        f.add(3, Sell, 105, 4);
        const auto r = f.book.modify(1, 105, 10);
        CHECK(r.filled == 4);
        CHECK(r.resting == 6);
        CHECK(f.book.best_bid() == 105);
        CHECK_FALSE(f.book.best_ask());
    }
    SECTION("rejected modify leaves the order intact") {
        CHECK(f.book.modify(1, 100, 0).status == Status::InvalidQty);
        CHECK(f.book.modify(1, 1001, 5).status == Status::PriceOutOfRange);
        CHECK(f.book.find(1)->qty == 10);
        CHECK(f.book.qty_at(100) == 20);
    }
}

TEST_CASE("bounds and quantity validation") {
    Fixture f;
    CHECK(f.add(1, Buy, 0, 1).status == Status::PriceOutOfRange);
    CHECK(f.add(1, Buy, 1001, 1).status == Status::PriceOutOfRange);
    CHECK(f.add(1, Buy, -5, 1).status == Status::PriceOutOfRange);
    CHECK(f.add(1, Buy, 10, 0).status == Status::InvalidQty);
    CHECK(f.add(1, Buy, 10, kMaxOrderQty + 1).status == Status::InvalidQty);
    CHECK(f.add(1, Buy, 1, 1).status == Status::Ok);
    CHECK(f.add(2, Sell, 1000, 1).status == Status::Ok);
    CHECK(f.book.qty_at(5000) == 0);
    CHECK(f.book.orders_at(-1) == 0);
    CHECK_THROWS(OrderBook<>({.min_price = 10, .max_price = 9}));
    CHECK_THROWS(OrderBook<>({.max_orders = 0}));
}

TEST_CASE("pool exhaustion keeps fills and frees are reused") {
    Fixture f(StpPolicy::None, 2);
    f.add(1, Sell, 100, 5);
    f.add(2, Buy, 90, 5);
    auto r = f.add(3, Buy, 91, 5);
    CHECK(r.status == Status::PoolExhausted);
    CHECK(r.cancelled == 5);
    CHECK(f.book.modify(2, 92, 5).status == Status::Ok);  // replace works at capacity
    r = f.add(4, Buy, 100, 8);  // fills id 1, freeing a slot
    CHECK(r.status == Status::Ok);
    CHECK(r.filled == 5);
    CHECK(r.resting == 3);
}

TEST_CASE("best price scans cross bitmap word and summary boundaries") {
    OrderBook<> book({.min_price = -10'000, .max_price = 500'000, .max_orders = 16});
    const Price prices[] = {-10'000, -9'937, -9'936, -5'904, 250'000, 500'000};
    OrderId id = 0;
    for (const Price p : prices) book.submit({.id = ++id, .side = Buy, .price = p, .qty = 1});
    for (int i = 5; i >= 0; --i) {
        REQUIRE(book.best_bid() == prices[i]);
        book.cancel(static_cast<OrderId>(i + 1));
    }
    CHECK_FALSE(book.best_bid());
    for (const Price p : prices) book.submit({.id = ++id, .side = Sell, .price = p, .qty = 1});
    for (const Price p : prices) {
        REQUIRE(book.best_ask() == p);
        book.submit({.id = 1000, .side = Buy, .type = OrderType::Market, .qty = 1});
    }
    CHECK_FALSE(book.best_ask());
}

TEST_CASE("events: contiguous sequence and absolute L2 quantities") {
    Fixture f;
    f.add(1, Sell, 100, 5);
    f.add(2, Sell, 100, 5);
    f.events.clear();
    f.add(3, Buy, 100, 7);
    REQUIRE(f.events.size() == 3);
    CHECK(f.events[0].qty == 5);
    CHECK(f.events[1].qty == 2);
    CHECK(f.events[2].type == EventType::Level);
    CHECK(f.events[2].side == Sell);
    CHECK(f.events[2].qty == 3);
    CHECK(f.events[2].order_count == 1);
    CHECK(f.events[1].seq == f.events[0].seq + 1);
    CHECK(f.events[2].seq == f.events[1].seq + 1);
}

TEST_CASE("order index survives heavy churn") {
    OrderBook<> book({.min_price = 1, .max_price = 10, .max_orders = 128});
    for (OrderId id = 1; id <= 100'000; ++id) {
        REQUIRE(book.submit({.id = id, .side = Buy, .price = 5, .qty = 1}).resting == 1);
        if (id > 100) REQUIRE(book.cancel(id - 100) == Status::Ok);
    }
    for (OrderId id = 99'901; id <= 100'000; ++id) REQUIRE(book.find(id));
    CHECK(book.open_orders() == 100);
}

TEST_CASE("object pool exhausts and recycles LIFO") {
    ObjectPool<Order> pool(2);
    Order* a = pool.acquire();
    Order* b = pool.acquire();
    REQUIRE(a);
    REQUIRE(b);
    CHECK_FALSE(pool.acquire());
    pool.release(a);
    CHECK(pool.acquire() == a);
    CHECK(pool.in_use() == 2);
}

TEST_CASE("SPSC ring: full, empty, wrap and cross-thread order") {
    SpscRingBuffer<int, 4> small;
    int v = 0;
    CHECK_FALSE(small.try_pop(v));
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 4; ++i) CHECK(small.try_push(i));
        CHECK_FALSE(small.try_push(4));
        for (int i = 0; i < 4; ++i) {
            REQUIRE(small.try_pop(v));
            CHECK(v == i);
        }
    }
    SpscRingBuffer<std::uint64_t, 128> ring;
    constexpr std::uint64_t n = 200'000;
    bool ordered = true;
    std::thread consumer([&] {
        for (std::uint64_t x = 0, got = 0; x < n;) {
            if (ring.try_pop(got)) ordered &= got == x++;
            else std::this_thread::yield();
        }
    });
    for (std::uint64_t i = 0; i < n;) {
        if (ring.try_push(i)) ++i;
        else std::this_thread::yield();
    }
    consumer.join();
    CHECK(ordered);
}

TEST_CASE("full ring drops events without blocking the engine") {
    SpscRingBuffer<MarketEvent, 2> ring;
    OrderBook<RingSink<2>> book({.min_price = 1, .max_price = 10, .max_orders = 8}, {ring});
    for (OrderId id = 1; id <= 5; ++id) book.submit({.id = id, .side = Buy, .price = 5, .qty = 1});
    CHECK(book.sink().dropped == 3);
    CHECK(book.open_orders() == 5);
}

TEST_CASE("submit, match, modify and cancel do not allocate") {
    OrderBook<> book({.min_price = 1, .max_price = 1000, .max_orders = 1024});
    const auto before = g_allocs.load();
    for (OrderId id = 1; id <= 500; ++id)
        book.submit({.id = id, .side = Sell, .price = 100 + static_cast<Price>(id % 7), .qty = 2});
    for (OrderId id = 1; id <= 100; ++id) book.modify(id, 200, 3);
    for (OrderId id = 101; id <= 200; ++id) book.cancel(id);
    book.submit({.id = 9000, .side = Buy, .type = OrderType::Market, .qty = 100'000});
    CHECK(g_allocs.load() == before);
    CHECK(book.open_orders() == 0);
}
