# ⚡ LOB Engine

**A high-performance C++20 Limit Order Book Matching Engine designed for deterministic, low-latency trade execution.**

LOB Engine implements a price-time priority matching system with a focus on predictable execution, cache-efficient memory layouts, and allocation-free hot-path operations.

Built with a fixed-capacity object pool, open-addressing order index, hierarchical price-level bitmaps, and wait-free SPSC event rings, the engine is designed to minimize memory overhead and execution latency.

The project also includes a benchmarking framework for measuring throughput, execution latency, and heap allocations, a comprehensive Catch2 test suite, and a real-time market depth viewer powered by FastAPI and WebSockets.

## ✨ Key Features

- **Low-Latency Matching:** Price-time priority matching with optimized order book operations.
- **Zero Hot-Path Allocations:** Pre-allocated object pools eliminate dynamic heap allocations during matching.
- **Efficient Price-Level Discovery:** Two-level bitmap indexing enables fast traversal of non-empty price levels.
- **Cache-Aware Design:** Cache-line-aligned data structures minimize false sharing and improve memory access efficiency.
- **Deterministic Execution:** Single-writer architecture with predictable order processing.
- **Non-Blocking Event Streaming:** SPSC ring buffers publish market events without blocking the matching thread.
- **Comprehensive Order Support:** Limit, Market, Immediate-or-Cancel (IOC), and Fill-or-Kill (FOK).
- **Self-Trade Prevention:** Configurable STP policies for managing orders from the same owner.
- **Performance Benchmarking:** RDTSC-based cycle measurements, throughput reporting, and allocation tracking.
- **Live Market Visualization:** FastAPI and WebSocket-based viewer for real-time order book depth and market events.

## 🏗️ System Architecture

### 1. Order Matching Engine

The core matching engine implements a single-writer architecture using price-time priority (FIFO) execution.

- Buy orders are matched against the lowest available ask.
- Sell orders are matched against the highest available bid.
- Orders at the same price level are executed in FIFO arrival order.
- Empty price levels are efficiently skipped using hierarchical bitmaps.

**Price-level management:**
- Supports price levels within the configured range `[min_price, max_price]`, up to \(2^{26}-1\) levels.
- Each `PriceLevel` maintains an intrusive doubly-linked FIFO queue.
- A two-level `LevelBitmap` accelerates searches for the next or previous non-empty price level without scanning empty slots linearly.

### 2. Order Types and Execution Semantics

| Order Type | Execution Behaviour |
|---|---|
| Limit | Executes immediately against available liquidity, with the remaining quantity resting on the book. |
| Market | Executes against available opposing liquidity without a specified limit price. |
| IOC | Executes available quantity immediately and cancels the remainder. |
| FOK | Executes entirely or is rejected without modifying book state. |

**Order modification semantics:**

- Quantity decreases at the same price preserve existing FIFO priority.
- Price changes or quantity increases remove and re-enter the order, potentially triggering matching.
- Rejected modifications leave the existing book state unchanged.

**Fill-or-Kill (FOK) validation:**

FOK orders undergo a pre-execution `can_fill` check before any state mutation. The validation accounts for self-trade prevention policies, ensuring that orders that cannot be completely filled are rejected without changing the order book or generating execution events.

### 3. Self-Trade Prevention (STP)

Self-Trade Prevention prevents orders belonging to the same owner from unintentionally matching against each other.

Supported policies:

| Policy | Behaviour |
|---|---|
| `None` | Allows matching without STP cancellation. |
| `CancelResting` | Cancels the existing resting order. |
| `CancelIncoming` | Cancels the incoming order. |
| `CancelBoth` | Cancels both orders. |

STP is configurable per order/session. Owner ID `0` represents an anonymous participant and is exempt from STP cancellation.

### 4. Memory Management and Data Structures

The engine uses pre-allocated memory and cache-conscious data structures to reduce runtime overhead.

**Object Pool**
- Fixed-capacity intrusive LIFO free list.
- Pre-allocated `Order` slots.
- Deterministic slot allocation and reuse.
- Eliminates heap allocation during normal matching operations.

**Order Index**
- Open-addressing hash table with linear probing.
- `splitmix64` hash function.
- Backward-shift deletion to maintain probe-chain integrity.
- Maintains a maximum load factor of 0.5.

**Cache Optimization**
- `Order` and `MarketEvent` structures are aligned to 64-byte cache lines.
- `PriceLevel` structures are aligned to 32 bytes.
- Designed to reduce false sharing and improve data locality.

### 5. Event Streaming and Recovery

The matching engine publishes market events through a configurable non-blocking event sink.

Supported sink implementations:

- `NullSink`: Discards events when event publishing is not required.
- `RingSink<Capacity>`: Publishes events through a fixed-capacity SPSC ring buffer.
- Custom sinks: Allow integration with external event consumers.

**Event handling:**
- Monotonically increasing sequence numbers (`seq`) identify event ordering.
- The SPSC ring buffer uses a single-producer/single-consumer design.
- Events are dropped on buffer overflow rather than blocking the matching thread.
- Full order book snapshots allow downstream consumers to recover from missed Level 2 (L2) market data updates.

## 📁 Project Structure

```text
lob_engine/
│
├── include/
│   ├── types.hpp
│   ├── object_pool.hpp
│   ├── spsc_ring_buffer.hpp
│   └── order_book.hpp
│
├── benchmarks/
│   └── lob_bench.cpp
│
├── tests/
│   └── test_order_book.cpp
│
├── viewer/
│   ├── feed_main.cpp
│   └── server.py
│
├── requirements.txt
└── CMakeLists.txt
```

| File | Description |
|---|---|
| `types.hpp` | Core integer and enum types, `NewOrder`, `ExecReport`, and cache-aligned `Order` and `MarketEvent` structures. |
| `object_pool.hpp` | Fixed-capacity intrusive object pool for pre-allocated order storage. |
| `spsc_ring_buffer.hpp` | Fixed-capacity SPSC ring buffer for non-blocking event transmission. |
| `order_book.hpp` | Single-writer `OrderBook<Sink>`, open-addressing `OrderIndex`, and hierarchical `LevelBitmap`. |
| `lob_bench.cpp` | Performance benchmark with workload generation, allocation counting, throughput, and latency measurements. |
| `test_order_book.cpp` | Catch2 v3.7.1 unit tests and regression tests. |
| `feed_main.cpp` | Synthetic order-flow generator and matching engine that streams JSON snapshots and market events to stdout. |
| `server.py` | FastAPI and WebSocket server providing live order book updates at 10 Hz. |
| `requirements.txt` | Python dependencies for the market data viewer. |
| `CMakeLists.txt` | CMake configuration for the core library, executables, and CTest integration. |

## 🛠️ Build and Installation

### Requirements

- CMake 3.20 or later
- C++20-compatible compiler
- Python 3.9+
- Internet connection during initial CMake configuration to retrieve Catch2 v3.7.1 through FetchContent

### Build the Project

Clone the repository:

```bash
git clone https://github.com/YHLeong/Limit-Order-Book-Matching-Engine.git
cd Limit-Order-Book-Matching-Engine
```

Configure the project:

```bash
cmake -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON
```

Compile:

```bash
cmake --build build -j
```

Run the test suite:

```bash
ctest --test-dir build --output-on-failure
```

### CMake Configuration Options

| Option | Default | Description |
|---|---|---|
| `LOB_NATIVE` | `ON` | Enables `-march=native` for architecture-specific compiler optimizations. |
| `BUILD_TESTING` | Enabled when configured | Builds `lob_tests` when the test source is available. |

**Platform-specific configuration:**

- MinGW builds use static linking through `-static`.
- The build system probes for `-Wa,-muse-unaligned-vector-move` support.

## ⏱️ Performance Benchmarking

The project includes a dedicated benchmarking executable, `lob_bench`, designed to evaluate matching engine performance under synthetic order flow.

The benchmark measures:

- **Throughput:** Number of processed events per second.
- **Execution Latency:** Cycle-level timing using the RDTSC instruction.
- **Memory Allocations:** Tracks scalar heap allocations through overridden `operator new` and `operator delete`.
- **Matching Performance:** Separates engine-only performance from engine-plus-SPSC-feed performance.

A shadow order book generates realistic cancellation and modification workloads to provide more representative benchmark conditions.

### Run the Benchmark

```bash
./build/lob_bench [events=2000000] [seed=42]
```

Example:

```bash
./build/lob_bench 2000000 42
```

The benchmark runs two configurations:

1. **Engine Only:** Measures the matching engine without event feed overhead.
2. **Engine + SPSC Feed:** Measures matching performance with market event publication enabled.

The allocation counter is used to verify that normal matching operations do not perform heap allocations on the hot path.

## 🌐 Real-Time Market Depth Viewer

The project includes a lightweight market data viewer that visualizes the order book through a FastAPI backend and WebSocket connection.

The viewer receives synthetic order flow from `lob_feed` and streams market data to connected clients.

**Viewer capabilities:**
- Live Level 2 order book snapshots.
- Market event streaming.
- Synthetic order flow generation.
- WebSocket-based data transmission.
- Configurable order generation rate.
- Automatic feed process management through the FastAPI server.

### Install Dependencies

```bash
pip install -r requirements.txt
```

### Start the Viewer

```bash
uvicorn viewer.server:app --host 127.0.0.1 --port 8000
```

The server automatically launches the `lob_feed` executable and manages its lifecycle.

### Configuration

The viewer supports the following environment variables:

| Variable | Default | Description |
|---|---|---|
| `LOB_FEED` | `build/lob_feed` or `build/lob_feed.exe` | Path to the feed executable. |
| `LOB_RATE` | `500` | Synthetic orders generated per second. |

### Run the Feed Independently

The feed generator can also be executed without the FastAPI server.

```bash
./build/lob_feed [orders_per_second=500] [total_orders=0]
```

Example:

```bash
./build/lob_feed 1000 100000
```

A `total_orders` value of `0` runs without a predefined order limit.

## 🧪 Testing

The matching engine is validated using Catch2 v3.7.1.

The test suite covers order book functionality and regression scenarios, including:

- Price-time priority matching.
- Order submission and cancellation.
- Order modification and queue priority.
- Limit and market order execution.
- IOC and FOK execution semantics.
- Self-trade prevention policies.
- Order index operations.
- Price-level bitmap traversal.
- Event publication and sequence tracking.
- Order book state consistency.

Run the complete test suite:

```bash
ctest --test-dir build --output-on-failure
```

---

## 🧰 Technology Stack

| Category | Technologies |
|---|---|
| Core Language | C++20 |
| Build System | CMake |
| Testing | Catch2 v3.7.1, CTest |
| Performance Measurement | RDTSC, custom allocation counter |
| Memory Management | Fixed-capacity Object Pool |
| Data Structures | Open-Addressing Hash Table, Hierarchical Bitmaps, Intrusive Linked Lists |
| Concurrency | SPSC Ring Buffer |
| Backend | Python, FastAPI |
| Real-Time Communication | WebSockets |
| Market Data | JSON, Level 2 Order Book |

## 🎯 Design Objectives

LOB Engine is developed around four core engineering objectives:

1. **Performance:** Minimize execution overhead through pre-allocation, efficient indexing, and cache-conscious data structures.
2. **Determinism:** Maintain predictable order matching and execution semantics through a single-writer architecture.
3. **Reliability:** Enforce consistent order book state through validation, regression testing, and explicit execution rules.
4. **Extensibility:** Provide configurable event sinks and a separate market data interface for downstream integration.

The result is a modular C++20 matching engine that combines exchange-style order processing, low-level memory optimization, performance measurement, and real-time market data visualization.