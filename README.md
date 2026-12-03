# TopK Storage Layout Simulator & SG-TopK Benchmark Suite (C++20)

A standalone C++20 simulator and real-RocksDB benchmark suite for evaluating Top-K data type designs in **Apache Kvrocks** under stateless-process, RocksDB-persisted, and uncompressed-WAL master-replica replication constraints.

- **SG-TopK Design & 7-Suite Head-to-Head Benchmark Report (Proposed)**: **[doc/sg-topk-design-and-benchmark.md](doc/sg-topk-design-and-benchmark.md)**
- **Baseline Exploration Report (`M1`–`M13` `CC` & `H1`–`H13` `HK` from Discussion #3837)**: [doc/topk-exploration-report.md](doc/topk-exploration-report.md)
- **Module APIs & Call Graph**: [doc/api-and-call-graph.md](doc/api-and-call-graph.md)

## 1. Summary of Findings (`SG-TopK` vs. `M10` & `H10`)

- **Proposed Unified Design — `SG-TopK` (`sg/sg_metadata.h`, `sg/sg_topk.h`)**:
  - Four-segment RocksDB layout (`'D'` compact prefix hot directory + `'H'` `512 B` hot counter pages + `'V'` isolated raw strings + `'B'` `512 B` pages of `16 x 32 B` naturally aligned 7-slot buckets `[fp16 x 7][cnt16 x 5][cnt32 x 2]`) with per-key CSPRNG-seeded `SipHash-2-4`.
  - **Accuracy**: Passes **`16 / 20`** main accuracy-grid points (`4 / 4` already at `4 KiB`, vs. `14 / 20` for `M10` and `9 / 20` for `H10`), eliminates `16b4`'s single-32-bit-slot elephant clamping (`P3_wh ARE = 0.0000` vs. `M10`'s `0.2474`), and guarantees strict exact-`k` consistency across `TOPK.QUERY`, `TOPK.LIST`, and eviction replies.
  - **Single-Instance Real RocksDB (`P1`–`P6`)**: Cuts physical WAL volume by **`3.1x` at `k = 100`** (`88.0 MiB` vs. `273.3 MiB`) and **`22.3x` at `k = 1000, 256 B`** (`106.1 MiB` vs. `2,365.9 MiB`), with **`22.7x` lower P99 latency** (`118.8 us` vs. `2,693.6 us`).
  - **Cache Penetration & Sparse Keys**: Reduces Compaction writes by **`2.23x` vs. `M10`** (`9.08x` vs. `H10`) under `4x` Block Cache oversubscription (`92.3%` cache hit), and shrinks compacted SST size by **`5.0x` vs. `M10`** (`7.51 MiB` vs. `37.63 MiB`, `0` `'B'` pages allocated) across `2,000` sparse cold keys.
  - **Master-Replica `16 GiB` WAL Survival Window**: Extends replica catch-up window at `k = 1000, Batch = 1` (`20K items/s`) from **`1.1 min` (`M10`, `116.5x` WAL amp)** to **`18.4 min` (`SG-TopK`, `6.94x` WAL amp)** while delivering **`5.4x` higher** single-thread RocksDB throughput (`70.4 K` vs. `13.0 K items/s`).

## 2. Directory Structure

```text
.
├── CMakeLists.txt             # C++20 simulator, unit tests, and standalone RocksDB benchmark build
├── sg_bench_rocksdb.cc        # 7-suite head-to-head benchmark (SG-TopK vs. M10, M1, H10 on RocksDB)
├── bench_main.cc              # Baseline SCOR benchmark CLI (M1-M13, H1-H13)
├── main.cc                    # Compile-time matrix instantiation entry
├── kvrocks_stats.conf         # Kvrocks config with periodic RocksDB stats dump
├── sg/                        # Proposed SG-TopK implementation
│   ├── sg_metadata.h          # SipHash-2-4, SGParams, and 44B big-endian SGMetadata codec
│   └── sg_topk.h              # SGTopK<KV> 4-segment ('D', 'H', 'V', 'B') engine & PageCache
├── common/                    # Shared infrastructure for CC, HK, and trace generation
├── cc/                        # Cuckoo Counter implementation (M1-M13, 16b4)
├── hk/                        # HeavyKeeper implementation (H1-H13)
├── scripts/
│   ├── plot_sg_figures.py     # Generates doc/images/sg_01..sg_04_*.svg figures
│   └── ...                    # Baseline SCOR runners and log parsers
├── tests/
│   ├── stage1_test.cc .. stage4_heap_fixed_test.cc
│   └── stage5_sg_test.cc      # Unit tests for SG-TopK semantics, codecs, and eviction invariants
└── doc/
    ├── sg-topk-design-and-benchmark.md  # SG-TopK design & 7-suite empirical comparison report
    ├── topk-exploration-report.md       # Baseline M1-M13 / H1-H13 exploration report
    ├── api-and-call-graph.md            # Baseline module API reference
    └── images/                          # SVG architecture and benchmark figures
```

## 3. Building and Running

### 3.1 Build with Standalone Real RocksDB Benchmark (`librocksdb-dev`)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTOPK_SIM_STANDALONE_ROCKSDB=ON
cmake --build build -j

# Run all 5 unit test suites (stage1..stage5_sg_test)
ctest --test-dir build --output-on-failure

# Run individual or all 7 head-to-head benchmark suites (1..7 or all)
./build/sg_bench_rocksdb --suite=all
```

### 3.2 Standalone In-Memory Build (Zero External Dependencies)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```
