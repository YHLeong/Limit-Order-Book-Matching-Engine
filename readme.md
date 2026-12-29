# ⚡ lob_engine

A C++20 limit order book matching engine engineered for deterministic, low-latency execution. It enforces zero hot-path heap allocations, uses wait-free single-producer/single-consumer (SPSC) event rings, verifies behavior with a Catch2 v3.7.1 test suite, measures cycle-level performance with an RDTSC benchmark harness, and exposes live market depth through a FastAPI/WebSocket viewer.

## 📁 Project Structure

- 📄 `include/types.hpp`: Core integer/enum types, `NewOrder`, `ExecReport`, and 64-byte cache-aligned `Order` and `MarketEvent` structs.
- 🧱 `include/object_pool.hpp`: Fixed-capacity intrusive LIFO pool for pre-allocated `Order` slots.
- 🔄 `include/spsc_ring_buffer.hpp`: Wait-free SPSC ring buffer for trivially copyable events.
- 📚 `include/order_book.hpp`: Single-writer `OrderBook<Sink>`, open-addressing `OrderIndex`, and two-level `LevelBitmap`.
- 📊 `benchmarks/lob_bench.cpp`: `lob_bench` executable with shadow-book workload generation, allocation counting, and throughput/latency reporting.
- 🧪 `tests/test_order_book.cpp`: `lob_tests` Catch2 v3.7.1 unit and regression suite.
- 📡 `viewer/feed_main.cpp`: `lob_feed` synthetic order-flow matcher streaming JSON lines (snapshots and events) to stdout.
- 🌐 `viewer/server.py`: FastAPI + WebSocket server streaming `lob_feed` book state at 10 Hz.
- 📦 `requirements.txt`: Python dependencies for the viewer (`fastapi`, `uvicorn[standard]`).
- 🛠️ `CMakeLists.txt`: CMake 3.20+ configuration for the `lob` interface target, executables, and CTest.

## 🏗️ Architecture

### ⚖️ Price-Time Priority and Book Representation

- Price levels span `[min_price, max_price]` up to `2^26 - 1` levels.
- Each 32-byte-aligned `PriceLevel` maintains a FIFO intrusive doubly-linked list of resting orders.
- `LevelBitmap` uses a two-level bitset structure to accelerate `next`/`prev` non-empty price level scans without linear empty-slot sweeps.

### 📝 Order Types and Execution Semantics

- **Supported types**: `Limit`, `Market`, `IOC`, and `FOK`.
- **FOK pre-check**: Runs an STP-aware `can_fill` check before mutating state so rejected orders do not alter the book or emit events.
- **Modify semantics**:
  - Quantity decreases at the same price preserve FIFO queue priority.
  - Price changes or quantity increases remove and re-enter the order (which can cross and match).
  - Rejected modifies leave book state unchanged.

### 🛡️ Self-Trade Prevention (STP)

- Configured per order/session via `StpPolicy`: `None`, `CancelResting`, `CancelIncoming`, and `CancelBoth`.
- Owner ID `0` is treated as anonymous and exempt from STP cancellation.

### 🧠 Indexing and Memory Layout

- `OrderIndex` maps order IDs using open addressing, linear probing, `splitmix64` hashing, and backward-shift deletion at `<= 0.5` load factor.
- `ObjectPool` provides deterministic slot reuse with an intrusive LIFO free list, avoiding heap fragmentation during matching.
- `Order` and `MarketEvent` are aligned to 64-byte cache lines to reduce false sharing and cross-line loads.

### 🌊 Event Streaming and Recovery

- `OrderBook<Sink>` publishes monotonic sequence numbers (`seq`) to a non-blocking sink (`NullSink`, `RingSink<Capacity>`, or custom).
- `SpscRingBuffer` drops events on overflow rather than blocking the single-writer matching thread.
- Full snapshots allow downstream consumers to recover from missed L2 deltas.

## 🔧 Building and Testing

Requirements: CMake 3.20+, a C++20 compiler, and network access during initial configuration so `FetchContent` can retrieve Catch2 v3.7.1.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### ⚙️ CMake Options

- `LOB_NATIVE` (default `ON`): Passes `-march=native` to the `lob` interface target.
- `BUILD_TESTING`: Builds `lob_tests` when `tests/test_order_book.cpp` is present.
- MinGW builds link with `-static` and probe for `-Wa,-muse-unaligned-vector-move`.

## ⏱️ Benchmarks

`lob_bench` overrides scalar `operator new` and `operator delete` to verify zero hot-path allocations, uses a shadow book to generate realistic cancels and modifies, and reports both `engine only` and `engine + SPSC feed` metrics.

```bash
./build/lob_bench [events=2000000] [seed=42]
```

## 🖥️ Viewer

Install Python dependencies:

```bash
pip install -r requirements.txt
```

Run the FastAPI server (spawns `lob_feed` for the lifetime of the process):

```bash
uvicorn viewer.server:app --host 127.0.0.1 --port 8000
```

Environment variables for `viewer/server.py`:

- 🛤️ `LOB_FEED`: Path to the `lob_feed` binary (defaults to `build/lob_feed` or `build/lob_feed.exe`).
- 🚦 `LOB_RATE`: Orders per second passed to `lob_feed` (default `500`).

Standalone feed CLI:

```bash
./build/lob_feed [orders_per_second=500] [total_orders=0]
```
