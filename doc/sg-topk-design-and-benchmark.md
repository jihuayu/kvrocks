# SG-TopK: Separated-Guarded Set-Associative Top-K Design and RocksDB Benchmarks for Apache Kvrocks

This document presents **SG-TopK (`Separated-Guarded Set-Associative TopK`)**, a stateless, RocksDB-native Top-K design and empirical benchmark evaluation built on top of the [Apache Kvrocks Discussion #3837](https://github.com/apache/kvrocks/discussions/3837) simulator baseline (`M10` / `CuckooCounter-16b4` and `H10` / `HeavyKeeper d=7`).

![SG-TopK Architecture](images/sg_01_architecture_light.svg)

## 1. Motivation: Workload Reality and Kvrocks Storage Constraints

Top-K structures in production Redis/Kvrocks deployments—such as L7 API gateway rate-limiting attribution, hot-key/slow-query telemetry, real-time trending leaderboards, and ad-click stream aggregation—exhibit three defining operational characteristics:

1. **Extreme Write-Heavy Asymmetry (`100:1` to `10,000:1` Writes vs. Reads)**: `TOPK.ADD` and `TOPK.INCRBY` sit directly on the request ingestion path, whereas `TOPK.QUERY` is invoked selectively and `TOPK.LIST` is polled periodically (e.g., every 1–60 seconds by control planes or dashboards).
2. **Stateless RocksDB Execution**: Kvrocks does not pin mutable per-key data structures in process memory across commands. Every command reconstructs state from RocksDB `Get` calls and commits mutations atomically via a `WriteBatch`.
3. **Uncompressed WAL Streaming Replication**: By default in Kvrocks (`src/config/config.cc`), `rocksdb.wal_compression = no` and `rocksdb.wal_size_limit_mb = 16384` (16 GiB). Master-replica replication (`ReplicationThread`) and `CLUSTERX MIGRATE` incremental catch-up stream raw `WriteBatch` records directly from RocksDB WAL files over TCP. Write amplification on `WriteBatch` therefore translates 1:1 into **master disk WAL I/O**, **cross-node replication bandwidth**, **replica replay CPU**, and **16 GiB WAL retention window shrinkage** (forcing expensive SST full-syncs during transient replica jitter).

### Limitations Identified in Baseline `M10 (CC-16b4)` and `H10 (HK d=7)`

Reviewing the `#3837` simulator (`cc/cuckoo_counter.h`, `hk/heavy_keeper.h`, `common/heap_fixed.h`) alongside `RedisBloom` (`src/rm_topk.c`) and `redis-py` (`TOPKCommands`) surfaced four architectural bottlenecks:

1. **RedisBloom Protocol & Budget Fidelity**: Clients such as `redis-py` (`topk().reserve(key, k, width, depth, decay)`) require all five positional parameters and expect `TOPK.INFO` to return `k`, `width`, `depth`, and `decay`. Power-of-two rounding via `std::bit_floor(budget / 32)` in `CCParams` silently discards up to `41.5%` of user-provisioned sketch capacity on standard RedisBloom defaults (`width=2000, depth=7` maps `112,000 B` down to `65,536 B`).
2. **Exact-`k` Consistency Violation in `CC` `(1 + epsilon) * k` Buffer**: Allowing up to `ceil((1 + epsilon) * k)` items in the heap causes `TOPK.QUERY` to return `1` for more than `k` distinct elements simultaneously, conflicting with `TOPK.LIST` (which truncates to `k`) and `TOPK.ADD` eviction notifications.
3. **Hot-Hit Dual Write Amplification (`21.2 KiB` `'H'` Blob at `k = 1000`)**: Under Zipfian traffic (`alpha = 1.0`), `50%–75%` of incoming items already belong to the Top-`k` set. In `M10` and `H10`, every hot hit updates 1–`d` `'B'` counter pages *and* rewrites the entire monolithic `'H'` metadata blob (`4 + 20 * k` bytes, reaching `20,004 B` at `k = 1000`), driving `116.5x` WAL amplification at `k = 1000, Batch = 1`.
4. **Cold Mouse Write Amplification & `16b4` Elephant Clamping**: In `M10`, every long-tail mouse arrival into a full bucket either overwrites the minimum slot (`maxloop = 0`) or triggers Cuckoo displacement, dirtying a `512 B` `'B'` page `100%` of the time. Furthermore, `16b4` provides only **one** 32-bit counter slot (`entries[3]`) per bucket; when `KickOverflow` displaces a second `> 65,535` elephant into an alternate bucket that already holds a larger 32-bit elephant, `cuckoo_counter.h` overwrites or clamps the counter (`ARE = 0.2474` on `P3_wh`).

## 2. SG-TopK Architecture and Storage Layout

SG-TopK adapts the *Separate-and-Guard* principle (HeavyGuardian, KDD '18) to a **single-probe, set-associative, page-partitioned RocksDB layout** with keyed `SipHash-2-4` fingerprinting.

### 2.1 RedisMetadata Compatibility (`0x0f` Escape Extension)

Because Kvrocks `RedisType` (`src/storage/redis_metadata.h`) occupies bits `3..0` of `flags` (`METADATA_TYPE_MASK = 0x0f`) and `kRedisCuckooFilter = 14` is the last regular slot, we reserve `kRedisExtendedType = 15 (0x0f)` as an escape sentinel followed immediately by a `1-byte ext_type` header before `expire` / `version` / `size`:

- Existing types (`1..14`) incur **zero** byte overhead and **zero** format migration; bits `6..4` (`0x70`) remain untouched for future global metadata encoding versions.
- Extended types (`TopK`, `TDigest`, `CountMinSketch`, etc.) add `1 byte` only on their own metadata keys and dispatch via a single predictable branch on cold metadata decode.

*(Note: The `0x0f` metadata extension should be proposed and reviewed in a dedicated upstream Kvrocks Discussion/PR decoupled from the TopK storage engine.)*

### 2.2 Metadata Value (`44 B` Big-Endian)

Stored in the Metadata CF under `[ns_len][ns][user_key]`:

| Offset | Field | Size | Description |
| --- | --- | --- | --- |
| `+0` | `SGMetadataHeader` | `44 B` | `k (u32)`, `width (u32)`, `depth (u32)`, `decay_bits (u64 IEEE-754)`, `num_buckets (u32)`, `buckets_per_page (u16 = 16)`, `page_bytes (u16 = 512)`, `hash_seed (u64 CSPRNG per key)`, `reserved (u64 = 0)` |

Parameter mapping preserves exact user `k, width, depth, decay` for `TOPK.INFO` while allocating `num_buckets = max(1, round((width * depth * 8) / 32))` 32-byte buckets without power-of-two truncation. Every key generates an independent 64-bit `hash_seed` upon `TOPK.RESERVE` and computes a non-zero 64-bit `SipHash-2-4` fingerprint (`fp64`), preventing adversarial hash-collision spoofing without reading raw strings on the hot path.

### 2.3 Four-Segment Subkey Layout (Default CF)

All subkeys share the standard Kvrocks prefix `[ns_len][ns][user_key][version:8B]` followed by a 1-byte segment tag:

1. **Subkey `'D'` — Compact Hot Directory (`12 + 8 * span` bytes)**:
   - Layout: `[occupied:u32][min_slot:u32][min_count:u32][fp64_0 ... fp64_{span-1}]`, where `span` is the highest occupied slot index `+ 1` (`span == 0` when empty, `span <= k` during cold start, `span == k` once full).
   - Cold-start sparse keys write only `12 + 8 * occupied` bytes instead of pre-zeroing `8 * k` bytes.
   - Once full (`occupied == k`), `'D'` is **not** rewritten on hot hits unless the minimum slot (`min_slot`) itself was incremented (which happens with probability `~1/k`, recomputed across `'H'` pages).
2. **Subkey `'H' + BE32(hp)` — Fixed `512 B` Hot Counter Pages**:
   - Layout: `128 x uint32_t` exact counters per page (`hp = slot / 128`; for `k <= 128`, the single page shrinks to `4 * span` bytes).
   - **Hot-Hit Fast Path**: When `fp64` matches `slot` in `'D'`, SG-TopK increments `H[hp][slot % 128]` in place and dirties **only one `<= 512 B` `'H'` page** (`0` `'B'` reads/writes, `0` `'V'` reads/writes, and `0` `'D'` writes whenever `slot != min_slot`).
3. **Subkey `'V' + BE32(slot)` — Isolated Raw Item Payloads**:
   - Stores raw member bytes for the `occupied <= k` currently tracked heavy hitters (`slot` in `[0, k-1]`).
   - Completely untouched during counter increments and `TOPK.QUERY`; read only when returning an evicted member's string from `TOPK.ADD` / `TOPK.INCRBY` or serving `TOPK.LIST`.
4. **Subkey `'B' + BE32(bp)` — Fixed `512 B` Cold Sketch Pages (`16 x 32 B` 7-Slot Buckets)**:
   - Single-bucket mapping `b = fp64 % num_buckets`, `bp = b / 16` (`1` page `Get`, zero multi-row `depth` fan-out, zero Cuckoo kickout loops).
   - Naturally aligned `32 B` bucket encoding:
     - `[0..13]`: `7 x uint16_t` secondary fingerprints (`fp16 = uint16_t(fp64 >> 48)`, non-zero)
     - `[14..23]`: `5 x uint16_t` counters (`slots 0..4`, range `0..65,535`)
     - `[24..31]`: `2 x uint32_t` wide counters (`slots 5..6`, range `0..4,294,967,295`)
   - Whenever a narrow counter (`0..4`) exceeds `65,535`, it swaps in-bucket with the smaller of the **two** 32-bit slots (`5..6`), eliminating single-slot elephant clamping.
   - **Cold-Start Direct Admission**: While `occupied < k`, distinct items insert directly into `'D' + 'H' + 'V'` without allocating any `'B'` pages (`0` `'B'` pages on sparse keys with `<= k` distinct items).
   - **Read-Only Probabilistic Mouse Filtering**: When a cold item misses all 7 slots of a full bucket, SG-TopK tests `pow(decay, min_cnt)` against the minimum slot. If decay fails (`~85%–95%` of long-tail mice once warm), **the `'B'` page stays clean (`0` dirty bytes, `0` WAL)**!
   - **Guarded Swap**: If a cold counter reaches `new_cold > min_count`, the cold item promotes into `min_slot` while the evicted former Top-`k` item (`min_count`) is demoted back into its home `'B'` bucket so its historical count is preserved.

### 2.4 Batch Coalescing (`PageCache`)

Within any multi-item `TOPK.ADD key e1 ... eN` or `TOPK.INCRBY`, a command-scoped `PageCache` coalesces repeated hits to `'D'`, `'H'`, `'B'`, and `'V'` in memory and emits each dirty subkey **at most once** to the RocksDB `WriteBatch`.

## 3. Comprehensive Benchmark Evaluation (`RocksDB 7.8.3`)

All benchmarks were executed via `sg_bench_rocksdb` against `librocksdb 7.8.3` configured to match `kvrocks_stats.conf` (`Snappy` L0–L1, `LZ4` L2+, `PinL0FilterAndIndexBlocksInCache = true`, `OptimizeFiltersForHits = true`, `10-bit` Bloom filter, uncompressed WAL) under **strictly equal counter memory budgets** across `SG-TopK`, `M10 (CC-16b4, ml=0)`, `M1 (CC Heap-Blob)`, and `H10 (HK d=7)`.

### 3.1 Suite 1 & Suite 2: 20-Point Accuracy Grid, Zipf Skewness, and High-Count Stress

Across the 20-point SCOR accuracy grid (`5 budgets {512 B, 4 KiB, 16 KiB, 64 KiB, 256 KiB} x 4 universes {10K, 100K, 500K, 1M}`, `k = 100`, `200K` commands, pass gate `Recall >= 0.98 && ARE <= 0.05`):

| Scheme | Grid Pass (`/ 20`) | `512 B` Extreme Corner (`Recall` / `ARE`) | `4 KiB` Tight Budget Pass (`/ 4`) | `>= 16 KiB` Pass (`/ 12`) | `2M` Stress (`16 KiB`, `alpha=1.2`) Logical Write |
| --- | --- | --- | --- | --- | --- |
| **`SG-TopK`** | **`16 / 20`** | **`0.87–0.92` / `0.008–0.017`** | **`4 / 4`** | **`12 / 12`** | **`799.5 MiB` (`Recall = 1.000`, `ARE = 0.0000`)** |
| `M10 (CC-16b4)` | `14 / 20` | `0.53–0.58` / `2.82–66.58` | `2 / 4` | `12 / 12` | `3,681.4 MiB` (`4.6x` higher) |
| `H10 (HK d=7)` | `9 / 20` | `0.09–0.11` / `0.21–0.65` | `0 / 4` | `9 / 12` | `7,560.6 MiB` (`9.5x` higher) |

Because SG-TopK protects the Top-`k` set in exact `'D' + 'H'` slots regardless of how small the `'B'` sketch is, it avoids `CC`'s catastrophic counter overestimation at `512 B` (`ARE` up to `66.58` in `M10` vs. `0.017` in `SG-TopK`) and passes `4 / 4` points already at `4 KiB`. Under Zipf skewness sweeps (`64 KiB`, `U = 100K`, `alpha = 0.6 / 1.0 / 1.4`), SG-TopK achieves `Recall = 1.000` across all three points while cutting logical write volume from `170.5 / 267.7 / 421.1 MiB` (`M10`) down to **`88.8 / 85.6 / 78.0 MiB`** — uniquely writing *less* as traffic becomes hotter (`alpha = 1.4`) because hot hits bypass `'B'` completely.

### 3.2 Suite 3: Single-Instance Real RocksDB Inflection Points (`P1`–`P6`)

![Single-Instance Real RocksDB WAL and P99 Latency](images/sg_02_single_rocksdb_qheap_light.svg)

Measured on isolated real RocksDB instances (`200K` write-heavy commands + `20K` warmup, `64 KiB` budget, `full_compact = true`):

| Case (`k`, Item Size) | `SG-TopK` WAL / P99 / ARE | `M10 (CC-16b4)` WAL / P99 / ARE | `M1 (CC-Blob)` WAL / P99 | `H10 (HK d=7)` WAL / P99 / Recall |
| --- | --- | --- | --- | --- |
| `P1_wh` (`k=10, 13B`) | **`76.3 MiB` / `25.9 us` / `0.0000`** | `126.2 MiB` / `37.3 us` / `0.0000` | `129.9 MiB` / `27.6 us` | `580.5 MiB` / `70.2 us` / `1.000` |
| `P2_wh` (`k=100, 13B`) | **`87.9 MiB` / `49.3 us` / `0.0000`** | `273.5 MiB` / `57.5 us` / `0.0000` | `332.9 MiB` / `38.0 us` | `699.5 MiB` / `149.7 us` / `1.000` |
| `P3_wh` (`k=100, 128B`) | **`88.0 MiB` / `51.4 us` / `0.0000`** | `273.3 MiB` / `58.8 us` / **`0.2474`** | `1,185.0 MiB` / `65.4 us` | `699.8 MiB` / `119.6 us` / `1.000` |
| `P4_wh` (`k=500, 13B`) | **`98.6 MiB` / `69.3 us` / `0.0000`** | `1,135.8 MiB` / `156.6 us` / `0.0006` | `1,528.8 MiB` / `159.4 us` | `1,359.6 MiB` / `324.9 us` / `0.924` |
| `P5_wh` (`k=1000, 13B`) | **`105.9 MiB` / `108.3 us` / `0.0001`** | `2,362.2 MiB` / `2,382.3 us` / `0.0085` | `3,216.6 MiB` / `301.8 us` | `2,172.2 MiB` / `2,549.5 us` / `0.872` |
| `P6_wh` (`k=1000, 256B`) | **`106.1 MiB` / `118.8 us` / `0.0002`** | `2,365.9 MiB` / `2,693.6 us` / `0.0088` | `29,216.1 MiB` / `881.5 us` | `2,172.9 MiB` / `2,997.9 us` / `0.875` |
| `P6_rh` (`k=1000, 256B`, read-heavy) | **`8.2 MiB` / P50 `18.0 us`** | `51.1 MiB` / P50 `79.9 us` | `631.5 MiB` / P50 `165.1 us` | `53.4 MiB` / P50 `113.1 us` |

Key observations:
- At `P6_wh (k=1000, 256 B)`, SG-TopK cuts physical RocksDB WAL volume by **`22.3x` vs. `M10`** (`106.1 MiB` vs. `2,365.9 MiB`) and **`275x` vs. `M1`** (`29,216.1 MiB`), while reducing P99 command latency by **`22.7x` vs. `M10`** (`118.8 us` vs. `2,693.6 us`).
- Increasing payload size from `13 B` (`P5_wh`) to `256 B` (`P6_wh`) increases SG-TopK's WAL by only `0.2 MiB` (`+0.2%`), confirming complete hot-path payload isolation.
- On `P3_wh`, `M10` suffers `ARE = 0.2474` due to single-32-bit-slot collision clamping, whereas SG-TopK maintains `Recall = 1.0000, ARE = 0.0000`.

### 3.3 Suite 4 & Suite 5: Multi-Instance Cache Penetration and Sparse Cold Keys

![Multi-Instance Cache Penetration and Sparse Cold Keys](images/sg_03_multi_instance_rocksdb_light.svg)

| Workload | Metric | `SG-TopK` | `M10 (CC-16b4)` | `M1 (CC-Blob)` | `H10 (HK d=7)` |
| --- | --- | --- | --- | --- | --- |
| **Suite 4: Cache Penetration** (`500` keys = `32 MiB` counter WS on `8 MiB` Block Cache, `Q_cache = 4.0`, `250K` cmds, `64 B`) | Physical WAL | **`147.4 MiB`** | `323.6 MiB` (`2.2x`) | `858.3 MiB` (`5.8x`) | `995.7 MiB` (`6.8x`) |
| | MemTable Flush | **`96.1 MiB`** | `224.8 MiB` (`2.3x`) | `648.9 MiB` (`6.8x`) | `861.9 MiB` (`9.0x`) |
| | Compaction Write | **`362.8 MiB`** | `808.5 MiB` (`2.2x`) | `1,619.3 MiB` (`4.5x`) | `3,296.0 MiB` (`9.1x`) |
| | Block Cache Hit / P99 | **`92.3%` / `393.0 us`** | `88.0%` / `696.2 us` | `85.5%` / `2,223.2 us` | `67.4%` / `2,157.2 us` |
| **Suite 5: 2,000 Sparse Cold Keys** (`100K` cmds = `50` cmds/key, `0` warmup, `64 B`, `full_compact`) | Physical WAL | **`63.9 MiB`** | `99.7 MiB` (`1.6x`) | `198.8 MiB` (`3.1x`) | `381.1 MiB` (`6.0x`) |
| | MemTable Flush | **`10.6 MiB`** | `50.6 MiB` (`4.8x`) | `92.3 MiB` (`8.7x`) | `316.8 MiB` (`30.0x`) |
| | Compacted SST / `'B'` Pages | **`7.5 MiB` (`0` pages)** | `37.6 MiB` (`59K` pages) | `36.0 MiB` (`59K` pages) | `122.0 MiB` (`226K` pages) |

*(Note: Under `Q_cache = 2.0` across 3 independent random seeds `42/101/202`, SG-TopK similarly averaged `143.7 MiB` WAL, `265.8 MiB` Compaction write, and `93.1%` Block Cache hit vs. `M10`'s `321.2 MiB` WAL and `441.6 MiB` Compaction write. On Suite 5, `M10` and `H10` reproduced `#3837`'s published `99.2 MiB / 37.6 MiB` and `381.6 MiB / 122.4 MiB` figures within `< 0.5%`, confirming exact environment parity.)*

### 3.4 Suite 6: Non-Stationary Hotspot Drift (`Phase 1 -> Phase 2`)

When traffic shifts completely after `200K` commands from an old Zipfian working set (`E1_*`) to a disjoint new working set (`E2_*`, `200K` commands, `k = 100`):

- **Single Persistent Key**: `SG-TopK`, `M10`, and `H10` **all** stall at `Phase-2 Recall = 0.5000`. Neither `CC` nor `HK` (`decay = 0.9`) ages out inactive historical Top-`k` leaders (in IEEE-754 double precision, `pow(0.9, 7075)` underflows to `0.0`, freezing decayed replacement).
- **Recommended Kvrocks Pattern (Time-Windowed Keys, e.g., `topk:api:2026120314` + `EXPIRE`)**: All schemes recover `Phase-2 Recall = 1.0000`, while SG-TopK's cold-start direct admission and compact `'D'` prefix keep total WAL at **`183.4 MiB`** (`3.85x` lower than `M10`'s `706.5 MiB` and `9.24x` lower than `H10`'s `1,693.9 MiB`).

### 3.5 Suite 7: Batch Throughput and `16 GiB` Master-Replica WAL Survival Window

![Master-Replica 16 GiB WAL Survival Window and Throughput](images/sg_04_replication_and_throughput_light.svg)

Under mixed `TOPK.ADD (85%) / TOPK.INCRBY (15%)` streams (`150K` item updates, `64 B` items, `64 KiB` budget) assuming a master ingesting `20,000 items/sec` with Kvrocks' default `rocksdb.wal_size_limit_mb = 16384` and `wal_compression = no`:

| Configuration | Scheme | Physical WAL (`150K` items) | WAL Replication Amp (`WAL / Raw Payload`) | `16 GiB` WAL Window @ `20K items/s` | Single-Thread RocksDB Throughput |
| --- | --- | --- | --- | --- | --- |
| `k = 100, Batch = 1` | **`SG-TopK`** | **`74.1 MiB`** | **`4.63x`** | **`27.6 min`** | **`86.7 K items/s`** |
| | `M10 (CC-16b4)` | `222.5 MiB` | `13.89x` | `9.2 min` | `47.1 K items/s` |
| | `H10 (HK d=7)` | `375.7 MiB` | `23.45x` | `5.5 min` | `24.7 K items/s` |
| `k = 100, Batch = 50` | **`SG-TopK`** | **`42.2 MiB`** | **`3.85x`** | **`48.5 min`** | **`265.2 K items/s`** |
| | `M10 (CC-16b4)` | `70.6 MiB` | `6.43x` | `29.0 min` | `117.7 K items/s` |
| | `H10 (HK d=7)` | `134.4 MiB` | `12.25x` | `15.2 min` | `61.3 K items/s` |
| `k = 1000, Batch = 1` | **`SG-TopK`** | **`111.2 MiB`** | **`6.94x`** | **`18.4 min`** | **`70.4 K items/s`** |
| | `M10 (CC-16b4)` | `1,867.2 MiB` | **`116.54x`** | **`1.1 min` (Full-Sync risk)** | `13.0 K items/s` |
| | `H10 (HK d=7)` | `1,608.2 MiB` | **`100.37x`** | **`1.3 min` (Full-Sync risk)** | `10.4 K items/s` |
| `k = 1000, Batch = 50` | **`SG-TopK`** | **`54.2 MiB`** | **`4.94x`** | **`37.8 min`** | **`229.2 K items/s`** |
| | `M10 (CC-16b4)` | `125.2 MiB` | `11.41x` | `16.4 min` | `60.7 K items/s` |
| | `H10 (HK d=7)` | `184.7 MiB` | `16.83x` | `11.1 min` | `29.0 K items/s` |

At `k = 1000, Batch = 1`, `M10` amplifies `1.28 MiB/s` of user items into **`149.2 MiB/s`** of uncompressed WAL stream, saturating `1 Gbps` replica links and exhausting the `16 GiB` WAL ring buffer in **66 seconds**. SG-TopK keeps replication amplification at **`6.94x`** (`8.9 MiB/s`, **`18.4 minutes`** survival window) and delivers **`5.4x` higher** RocksDB write throughput (`70.4 K/s` vs. `13.0 K/s`).

## 4. Reproducing the Benchmarks

```bash
# Configure and build all simulator targets, unit tests, and the standalone RocksDB benchmark
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTOPK_SIM_STANDALONE_ROCKSDB=ON
cmake --build build -j

# Run unit tests (stage1..stage4 + stage5_sg_test)
ctest --test-dir build --output-on-failure

# Run all 7 SG-TopK vs. M10 / M1 / H10 benchmark suites
./build/sg_bench_rocksdb --suite=all

# Regenerate the 4 SVG figures in doc/images/
python3 scripts/plot_sg_figures.py
```

## 5. Conclusions and Proposed Upstream Path

1. **Decouple Metadata Extension from TopK**: Submit the `0x0f` (`kRedisExtendedType` + 1-byte `ext_type`) `RedisMetadata` escape mechanism as an independent Kvrocks Discussion and small prerequisite PR so future data structures (`TopK`, `TDigest`, `CMS`) share a clean, zero-regression type namespace while preserving `flags` bits `6..4`.
2. **Adopt SG-TopK Four-Segment Layout (`'D'`, `'H'`, `'V'`, `'B'`) as the Unified Engine**:
   - Full `RedisBloom` wire compatibility (`TOPK.RESERVE`, `ADD`, `INCRBY`, `QUERY`, `COUNT`, `LIST [WITHCOUNT]`, `INFO`) with exact `k` membership semantics and CSPRNG-seeded `SipHash-2-4`.
   - **`2.2x–22.3x` lower RocksDB WAL & replication traffic**, **`2.2x–9.1x` lower Compaction write volume** under Block Cache penetration, **`5.0x` smaller SST footprint** on sparse cold keys (`0` `'B'` pages allocated when `distinct <= k`), and **`1.8x–5.4x` higher real RocksDB write throughput** than `M10`.
3. **Document Time-Bucketed Key Rotation**: Explicitly recommend window-bucketed keys with `EXPIRE` for sliding/drifting Top-K workloads, where SG-TopK's zero-`'B'`-page cold start makes frequent key rotation cheap on both WAL and SST compaction.
