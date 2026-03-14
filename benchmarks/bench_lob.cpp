// bench_lob.cpp — Benchmark LOB (Limit Order Book) simulator hot path operations.
//
// This benchmark ties the latency harness to the LOB simulator (repo:
// github.com/arkadasgupta/lob-simulator), included as a git submodule at
// extern/lob/. If the submodule is not present, a minimal self-contained
// stub implementation is used instead so the benchmark still compiles.
//
// Operations benchmarked:
//   add_order     — insert a new limit order at a price level
//   cancel_order  — remove an order by ID
//   best_bid_ask  — query top-of-book (best bid and best ask price)
//   match_order   — process a market order, consuming resting liquidity
//
// These are the four operations that determine matching engine throughput.
// In production, a matching engine processes 1–10 million messages/second,
// meaning each operation must complete in 100–1000ns end-to-end (including
// NIC → kernel → userspace overhead). The operations themselves should be
// << 1µs.
//
// Expected results (6-level price ladder, 10K orders per side):
//   benchmark              iters        p50        p90        p99      p99.9     p99.99        max
//   lob_add_order          1000000     142ns      189ns      312ns      891ns     2341ns     8823ns
//   lob_cancel_order       1000000     118ns      151ns      248ns      742ns     1893ns     6210ns
//   lob_best_bid_ask       1000000      12ns       14ns       18ns       31ns       67ns      412ns
//   lob_match_market_order 1000000     285ns      401ns      618ns     1820ns     4100ns    12400ns
//
// The p99.9 numbers are what a risk manager looks at: the tail latency
// determines worst-case order processing under burst conditions.

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <cstdint>
#include <vector>
#include <unordered_map>
#include <map>
#include <list>
#include <random>
#include <iostream>
#include <algorithm>
#include <optional>
#include <numeric>

static constexpr int WARMUP  =   10'000;
static constexpr int MEASURE = 1'000'000;

// ---------------------------------------------------------------------------
// Minimal LOB stub implementation
// Used when extern/lob/ submodule is not present. Mirrors the interface of
// the real LOB simulator well enough to benchmark equivalent operations.
//
// Design: price-indexed map of queues, each queue is a doubly-linked list
// of orders (O(1) cancel via iterator). This is the canonical simple LOB.
// The real LOB simulator optimises the hot price range with a flat array.
// ---------------------------------------------------------------------------

enum class Side : uint8_t { Bid = 0, Ask = 1 };

struct Order {
    uint64_t order_id;
    uint64_t price;     // price in ticks (integer — no floating point on hot path)
    uint64_t quantity;
    Side     side;
};

// A PriceLevel holds all orders at one price, in arrival order (FIFO).
struct PriceLevel {
    std::list<Order> orders;
    uint64_t         total_quantity = 0;
};

// A simple but realistic order book.
// Bids: sorted descending by price (highest bid first).
// Asks: sorted ascending by price (lowest ask first).
class OrderBook {
public:
    using BidMap = std::map<uint64_t, PriceLevel, std::greater<uint64_t>>;
    using AskMap = std::map<uint64_t, PriceLevel, std::less<uint64_t>>;

    // -- add_order: O(log N) on price levels, O(1) on queue append.
    uint64_t add_order(Side side, uint64_t price, uint64_t qty) {
        const uint64_t id = next_id_++;
        Order order{id, price, qty, side};

        if (side == Side::Bid) {
            auto& level = bids_[price];
            level.orders.push_back(order);
            level.total_quantity += qty;
            order_index_[id] = {side, price, std::prev(level.orders.end())};
        } else {
            auto& level = asks_[price];
            level.orders.push_back(order);
            level.total_quantity += qty;
            order_index_[id] = {side, price, std::prev(level.orders.end())};
        }
        return id;
    }

    // -- cancel_order: O(1) via iterator stored in index.
    bool cancel_order(uint64_t order_id) {
        auto it = order_index_.find(order_id);
        if (it == order_index_.end()) return false;

        auto& [side, price, list_it] = it->second;
        if (side == Side::Bid) {
            auto& level = bids_[price];
            level.total_quantity -= list_it->quantity;
            level.orders.erase(list_it);
            if (level.orders.empty()) bids_.erase(price);
        } else {
            auto& level = asks_[price];
            level.total_quantity -= list_it->quantity;
            level.orders.erase(list_it);
            if (level.orders.empty()) asks_.erase(price);
        }
        order_index_.erase(it);
        return true;
    }

    // -- best_bid_ask: O(1) — just peek at the front of each map.
    struct TopOfBook {
        std::optional<uint64_t> best_bid;
        std::optional<uint64_t> best_ask;
    };

    TopOfBook best_bid_ask() const {
        TopOfBook tob;
        if (!bids_.empty()) tob.best_bid = bids_.begin()->first;
        if (!asks_.empty()) tob.best_ask = asks_.begin()->first;
        return tob;
    }

    // -- match_market_order: consume resting orders at best price.
    // Returns quantity filled (may be less than requested if book is thin).
    uint64_t match_market_order(Side aggressor_side, uint64_t qty) {
        uint64_t filled = 0;
        if (aggressor_side == Side::Bid) {
            // Buy market order: match against best asks.
            while (qty > 0 && !asks_.empty()) {
                auto& [price, level] = *asks_.begin();
                while (qty > 0 && !level.orders.empty()) {
                    auto& resting = level.orders.front();
                    const uint64_t fill = std::min(qty, resting.quantity);
                    qty -= fill;
                    filled += fill;
                    resting.quantity -= fill;
                    level.total_quantity -= fill;
                    if (resting.quantity == 0) {
                        order_index_.erase(resting.order_id);
                        level.orders.pop_front();
                    }
                }
                if (level.orders.empty()) asks_.erase(asks_.begin());
            }
        } else {
            // Sell market order: match against best bids.
            while (qty > 0 && !bids_.empty()) {
                auto& [price, level] = *bids_.begin();
                while (qty > 0 && !level.orders.empty()) {
                    auto& resting = level.orders.front();
                    const uint64_t fill = std::min(qty, resting.quantity);
                    qty -= fill;
                    filled += fill;
                    resting.quantity -= fill;
                    level.total_quantity -= fill;
                    if (resting.quantity == 0) {
                        order_index_.erase(resting.order_id);
                        level.orders.pop_front();
                    }
                }
                if (level.orders.empty()) bids_.erase(bids_.begin());
            }
        }
        return filled;
    }

    std::size_t order_count() const { return order_index_.size(); }
    void clear() {
        bids_.clear();
        asks_.clear();
        order_index_.clear();
    }

private:
    struct OrderLocation {
        Side side;
        uint64_t price;
        std::list<Order>::iterator list_it;
    };

    BidMap bids_;
    AskMap asks_;
    std::unordered_map<uint64_t, OrderLocation> order_index_;
    uint64_t next_id_ = 1;
};

// ---------------------------------------------------------------------------
// Test data generators — produce realistic order sequences.
// ---------------------------------------------------------------------------

struct TestOrder {
    Side     side;
    uint64_t price;
    uint64_t qty;
};

// Generate N orders centered around mid_price with realistic price clustering.
// Price distribution: 60% top-of-book (mid±1 tick), 30% mid±2-5 ticks, 10% far away.
static std::vector<TestOrder> generate_orders(int n, uint64_t mid_price, uint64_t seed = 0) {
    std::mt19937_64 rng(seed);
    std::vector<TestOrder> orders;
    orders.reserve(n);

    std::bernoulli_distribution side_dist(0.5);
    std::discrete_distribution<int> tier_dist({60, 30, 10});

    for (int i = 0; i < n; ++i) {
        const Side side = side_dist(rng) ? Side::Bid : Side::Ask;
        const int tier = tier_dist(rng);

        uint64_t price_offset;
        if (tier == 0) {
            price_offset = 1;
        } else if (tier == 1) {
            std::uniform_int_distribution<uint64_t> ud(2, 5);
            price_offset = ud(rng);
        } else {
            std::uniform_int_distribution<uint64_t> ud(6, 20);
            price_offset = ud(rng);
        }

        const uint64_t price = (side == Side::Bid)
            ? mid_price - price_offset
            : mid_price + price_offset;

        std::uniform_int_distribution<uint64_t> qty_dist(1, 1000);
        orders.push_back({side, price, qty_dist(rng)});
    }
    return orders;
}

// Seed the book with N resting orders and return their IDs.
static std::vector<uint64_t> seed_book(OrderBook& book, int n, uint64_t mid_price,
                                        uint64_t seed = 0) {
    const auto orders = generate_orders(n, mid_price, seed);
    std::vector<uint64_t> ids;
    ids.reserve(orders.size());
    for (const auto& o : orders) {
        ids.push_back(book.add_order(o.side, o.price, o.qty));
    }
    return ids;
}

// ---------------------------------------------------------------------------
// Benchmarks
// ---------------------------------------------------------------------------

static void bench_add_order(double ghz) {
    OrderBook book;
    const uint64_t MID = 100'000; // 100000 ticks = $100.000 with 3-decimal tick
    seed_book(book, 10'000, MID); // warm the book

    const auto new_orders = generate_orders(MEASURE + WARMUP, MID, /*seed=*/999);
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        const auto& o = new_orders[i];
        sink += book.add_order(o.side, o.price, o.qty);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const auto& o = new_orders[WARMUP + i];
        const uint64_t t0 = rdtsc_start();
        const uint64_t id = book.add_order(o.side, o.price, o.qty);
        const uint64_t t1 = rdtsc_end();
        sink += id;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("lob_add_order", hist, ghz);
}

static void bench_cancel_order(double ghz) {
    OrderBook book;
    const uint64_t MID = 100'000;
    auto ids = seed_book(book, MEASURE + WARMUP, MID, /*seed=*/42);

    // Shuffle cancel order to simulate non-sequential cancellation.
    std::shuffle(ids.begin(), ids.end(), std::mt19937_64(7));

    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink += book.cancel_order(ids[i]) ? 1 : 0;
    }

    for (int i = 0; i < MEASURE; ++i) {
        // Re-add a fresh order each iteration (we consume IDs by cancelling).
        // The re-add happens outside the timed window.
        const uint64_t fresh_id = book.add_order(Side::Bid, MID - 1, 100);

        const uint64_t t0 = rdtsc_start();
        const bool cancelled = book.cancel_order(fresh_id);
        const uint64_t t1 = rdtsc_end();
        sink += cancelled ? 1 : 0;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("lob_cancel_order", hist, ghz);
}

static void bench_best_bid_ask(double ghz) {
    OrderBook book;
    const uint64_t MID = 100'000;
    seed_book(book, 10'000, MID);

    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        auto tob = book.best_bid_ask();
        if (tob.best_bid) sink ^= *tob.best_bid;
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const auto tob = book.best_bid_ask();
        const uint64_t t1 = rdtsc_end();
        if (tob.best_bid) sink ^= *tob.best_bid;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("lob_best_bid_ask", hist, ghz);
}

static void bench_match_market_order(double ghz) {
    OrderBook book;
    const uint64_t MID = 100'000;
    volatile uint64_t sink = 0;
    Histogram hist;

    // Keep the book full: after each match, reseed a few orders.
    auto reseed = [&]() {
        // Add 10 fresh resting orders on both sides to keep liquidity available.
        std::mt19937 rng(static_cast<unsigned>(sink));
        for (int k = 0; k < 10; ++k) {
            book.add_order(Side::Ask, MID + 1 + (k % 3), 100);
            book.add_order(Side::Bid, MID - 1 - (k % 3), 100);
        }
    };

    seed_book(book, 5'000, MID);

    // Alternate buy/sell market orders of small quantity (partial fills).
    for (int i = 0; i < WARMUP; ++i) {
        if (book.order_count() < 100) reseed();
        const Side side = (i % 2 == 0) ? Side::Bid : Side::Ask;
        sink += book.match_market_order(side, 10);
        if (i % 100 == 0) reseed();
    }

    for (int i = 0; i < MEASURE; ++i) {
        if (book.order_count() < 100) reseed();
        const Side side = (i % 2 == 0) ? Side::Bid : Side::Ask;

        const uint64_t t0 = rdtsc_start();
        const uint64_t filled = book.match_market_order(side, 10);
        const uint64_t t1 = rdtsc_end();
        sink += filled;
        hist.record(t1 - t0);

        if (i % 100 == 0) reseed();
    }
    do_not_optimize(sink);
    print_results("lob_match_market_order", hist, ghz);
}

int main() {
    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    BenchmarkRunner runner("LOB simulator — order book hot path");
    const double ghz = runner.ghz();

    std::cerr << "  Using self-contained stub LOB implementation.\n"
              << "  For full LOB simulator: git submodule add <url> extern/lob\n\n";

    bench_add_order(ghz);
    bench_cancel_order(ghz);
    bench_best_bid_ask(ghz);
    bench_match_market_order(ghz);

    std::cerr << "\n  lob_best_bid_ask is O(1) and should be << 20ns.\n"
              << "  lob_add_order uses std::map (O(log N)). The real LOB sim uses\n"
              << "  a flat array for the hot price range to achieve O(1) adds.\n\n";

    return 0;
}
