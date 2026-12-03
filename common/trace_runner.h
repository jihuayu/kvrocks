/**
 * @file trace_runner.h
 * @brief Workload and benchmark driver: seeded RNG, streaming Zipf generator, exact Top-K oracle, and RunOne/RunStream.
 *
 * Provides streaming ZipfCommandStream for multi-million-command runs with O(universe_size) memory,
 * without buffering all commands in a std::vector.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/execute_topk.h"
#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/topk_store.h"

namespace topk_sim {

/**
 * @brief Deterministic seeded RNG for reproducible equivalence checks and benchmarks.
 * @warning Algorithms must not call std::random_device directly; inject all randomness via Rng.
 */
class Rng {
 public:
  /// @param seed Fixed random seed.
  explicit Rng(uint64_t seed) : gen_(seed) {}

  /// @return Uniformly distributed 64-bit unsigned integer.
  uint64_t NextU64() { return gen_(); }

  /// @return Uniform double in [0.0, 1.0) for HK decay coin flips and Zipf sampling.
  double NextUnitDouble() { return dist_(gen_); }

 private:
  std::mt19937_64 gen_;
  std::uniform_real_distribution<double> dist_{0.0, 1.0};
};

/**
 * @brief Small static command trace for unit tests and calibration.
 */
struct Trace {
  std::vector<TopKCommand> commands;
};

/**
 * @brief Streaming Zipf workload configuration with O(universe_size) memory.
 */
struct WorkloadConfig {
  uint64_t total_commands = 100000;  ///< Total benchmark commands excluding initial RESERVE and final LIST.
  uint32_t universe_size = 100000;   ///< Number of distinct items (ranks 1..universe_size).
  double zipf_alpha = 1.0;           ///< Zipf skew parameter alpha (0.0 near-uniform, 1.0 typical web skew).
  uint32_t item_len = 13;            ///< Fixed generated item byte length (default 13 B).
  double add_ratio = 0.90;           ///< ADD command ratio.
  double incrby_ratio = 0.00;        ///< INCRBY command ratio.
  double query_ratio = 0.05;         ///< QUERY command ratio.
  double count_ratio = 0.04;         ///< COUNT command ratio.
  double list_ratio = 0.01;          ///< LIST command ratio.
  uint32_t incrby_max = 10;          ///< Max increment per INCRBY.
  uint64_t workload_seed = 20261122; ///< Shared workload RNG seed across all layouts.
};

/**
 * @brief Streaming Zipf command generator using inverse-CDF binary search.
 */
class ZipfCommandStream {
 public:
  explicit ZipfCommandStream(const WorkloadConfig &cfg)
      : cfg_(cfg), rng_(cfg.workload_seed) {
    BuildCdf();
  }

  /// @brief Reset stream to start so every layout replays the exact same sequence.
  void Reset() {
    rng_ = Rng(cfg_.workload_seed);
    emitted_ = 0;
    phase_ = Phase::kReserve;
    skip_final_list_ = false;
  }

  /// @brief Fork an independent worker stream for multi-threaded runs (reuses precomputed CDF).
  ZipfCommandStream ForkForWorker(uint64_t worker_seed, uint64_t worker_commands) const {
    ZipfCommandStream copy(*this);
    copy.cfg_.total_commands = worker_commands;
    copy.cfg_.workload_seed = worker_seed;
    copy.rng_ = Rng(worker_seed);
    copy.emitted_ = 0;
    copy.skip_final_list_ = true;
    copy.phase_ = (worker_commands > 0) ? Phase::kMain : Phase::kDone;
    return copy;
  }

  const WorkloadConfig &config() const { return cfg_; }

  /**
   * @brief Fetch the next command.
   * @param[out] out Output command.
   * @return True if a command was produced; false at end of stream.
   */
  bool Next(TopKCommand *out) {
    if (phase_ == Phase::kDone) return false;
    out->items.clear();
    out->increments.clear();

    if (phase_ == Phase::kReserve) {
      out->type = CommandType::kReserve;
      phase_ = (cfg_.total_commands > 0) ? Phase::kMain : Phase::kFinalList;
      return true;
    }

    if (phase_ == Phase::kMain) {
      double u = rng_.NextUnitDouble();
      double c_add = cfg_.add_ratio;
      double c_inc = c_add + cfg_.incrby_ratio;
      double c_qry = c_inc + cfg_.query_ratio;
      double c_cnt = c_qry + cfg_.count_ratio;

      if (u < c_add) {
        out->type = CommandType::kAdd;
        out->items.push_back(SampleItem());
      } else if (u < c_inc) {
        out->type = CommandType::kIncrBy;
        out->items.push_back(SampleItem());
        uint32_t inc = 1 + static_cast<uint32_t>(rng_.NextU64() % std::max<uint32_t>(1, cfg_.incrby_max));
        out->increments.push_back(inc);
      } else if (u < c_qry) {
        out->type = CommandType::kQuery;
        out->items.push_back(SampleItem());
      } else if (u < c_cnt) {
        out->type = CommandType::kCount;
        out->items.push_back(SampleItem());
      } else {
        out->type = CommandType::kList;
      }

      emitted_ += 1;
      if (emitted_ >= cfg_.total_commands) {
        phase_ = skip_final_list_ ? Phase::kDone : Phase::kFinalList;
      }
      return true;
    }

    // kFinalList: append a final LIST command for exact oracle accuracy evaluation.
    out->type = CommandType::kList;
    phase_ = Phase::kDone;
    return true;
  }

 private:
  enum class Phase { kReserve, kMain, kFinalList, kDone };

  void BuildCdf() {
    uint32_t n = std::max<uint32_t>(1, cfg_.universe_size);
    cdf_.resize(n);
    double sum = 0.0;
    for (uint32_t r = 1; r <= n; ++r) {
      sum += 1.0 / std::pow(static_cast<double>(r), cfg_.zipf_alpha);
      cdf_[r - 1] = sum;
    }
    for (double &v : cdf_) {
      v /= sum;
    }
    cdf_.back() = 1.0;
  }

  std::string SampleItem() {
    double u = rng_.NextUnitDouble();
    auto it = std::lower_bound(cdf_.begin(), cdf_.end(), u);
    uint32_t rank = static_cast<uint32_t>(std::distance(cdf_.begin(), it)) + 1;
    std::string s = "z" + std::to_string(rank);
    if (s.size() < cfg_.item_len) {
      s.append(cfg_.item_len - s.size(), '_');
    }
    return s;
  }

  WorkloadConfig cfg_;
  Rng rng_;
  std::vector<double> cdf_;
  uint64_t emitted_ = 0;
  Phase phase_ = Phase::kReserve;
  bool skip_final_list_ = false;
};

/**
 * @brief Accuracy metrics evaluated against the exact Top-K oracle.
 */
struct AccuracyMetrics {
  double recall = 0.0;     ///< Recall (fraction of true Top-K items found).
  double precision = 0.0;  ///< Precision (fraction of reported items in true Top-K).
  double are = 0.0;        ///< Average Relative Error (ARE).
};

/**
 * @brief Exact Top-K oracle tracking ground-truth counts to compute Recall / Precision / ARE.
 */
class ExactTopKOracle {
 public:
  void Observe(const TopKCommand &cmd) {
    if (cmd.type == CommandType::kAdd) {
      for (const auto &item : cmd.items) {
        freq_[item] += 1;
      }
    } else if (cmd.type == CommandType::kIncrBy) {
      for (size_t i = 0; i < cmd.items.size(); ++i) {
        uint32_t inc = (i < cmd.increments.size()) ? cmd.increments[i] : 1;
        freq_[cmd.items[i]] += inc;
      }
    }
  }

  AccuracyMetrics Evaluate(uint32_t k,
                           const std::vector<std::pair<std::string, uint32_t>> &predicted) const {
    AccuracyMetrics m;
    if (k == 0 || freq_.empty()) return m;

    std::vector<std::pair<uint64_t, std::string>> all;
    all.reserve(freq_.size());
    for (const auto &[item, cnt] : freq_) {
      all.emplace_back(cnt, item);
    }
    uint32_t actual_k = std::min<uint32_t>(k, static_cast<uint32_t>(all.size()));
    std::nth_element(all.begin(), all.begin() + (actual_k - 1), all.end(),
                     [](const auto &a, const auto &b) { return a.first > b.first; });
    uint64_t kth_threshold = all[actual_k - 1].first;

    std::unordered_set<std::string> true_topk;
    true_topk.reserve(actual_k * 2);
    for (const auto &[cnt, item] : all) {
      if (cnt >= kth_threshold) {
        true_topk.insert(item);
      }
    }

    uint32_t hits = 0;
    double sum_rel_err = 0.0;
    for (const auto &[item, est] : predicted) {
      auto it = freq_.find(item);
      uint64_t truth = (it != freq_.end()) ? it->second : 0;
      if (true_topk.find(item) != true_topk.end()) {
        hits += 1;
      }
      if (truth > 0) {
        double diff = std::abs(static_cast<double>(est) - static_cast<double>(truth));
        sum_rel_err += diff / static_cast<double>(truth);
      }
    }

    m.recall = static_cast<double>(hits) / static_cast<double>(actual_k);
    m.precision = predicted.empty() ? 0.0 : static_cast<double>(hits) / static_cast<double>(predicted.size());
    m.are = predicted.empty() ? 0.0 : sum_rel_err / static_cast<double>(predicted.size());
    return m;
  }

 private:
  std::unordered_map<std::string, uint64_t> freq_;
};

/**
 * @brief Per-case isolation and measurement options (eliminates cross-case warm state and supports warmup).
 */
struct RunOptions {
  uint64_t warmup_commands = 0;  ///< Warmup commands (excluding RESERVE); resets KVStats, latency, and RocksDB stats after warmup.
  bool collect_latency = false;  ///< Record per-command latency and compute P50 / P99 (us).
  std::string kvrocks_conf_path; ///< Path to kvrocks.conf in embedded RocksDB mode.
  std::string base_db_dir;       ///< Temp root dir in RocksDB mode; creates base_db_dir/case_id per case and cleans up.
  bool keep_db_dir = false;      ///< Keep db_dir after run when true.
  uint32_t num_instances = 1;    ///< Number of TopK keys sharing one Kvrocks Storage (1=single key, >1=multi-instance cache pressure).
  uint32_t num_threads = 1;      ///< Worker thread count (1=single-threaded; >1 shards keys across threads on one Storage).
  bool full_compact_for_space = false;  ///< Run full CompactRange after benchmark to measure lower-bound space amplification.
};

/**
 * @brief Physical storage metrics collected from embedded RocksDB.
 */
struct StorageMetrics {
  double p50_latency_us = 0.0;          ///< Per-command P50 latency (us).
  double p99_latency_us = 0.0;          ///< Per-command P99 latency (us).
  double block_cache_hit_ratio = 0.0;   ///< RocksDB block cache hit ratio.
  uint64_t compaction_write_bytes = 0;  ///< Background compaction write bytes.
  double throughput_ops_sec = 0.0;      ///< Wall-clock throughput during measurement phase (ops/sec).

  // WAL / Flush physical writes and write amplification (when RocksDB Statistics is available)
  bool has_rocksdb_stats = false;
  bool bg_wait_timed_out = false;       ///< True if WaitForCompact timed out.
  uint64_t wal_bytes = 0;               ///< Measurement-phase WAL bytes (WAL_FILE_BYTES delta).
  uint64_t flush_bytes = 0;             ///< Measurement-phase Flush bytes (FLUSH_WRITE_BYTES delta).
  double write_amp = 0.0;               ///< Write amp = (wal_bytes + flush_bytes + compaction_write_bytes) / write_bytes.

  // PrimarySubkey CF space usage and space amplification (RocksDB mode only)
  bool has_space_metrics = false;
  uint64_t logical_data_bytes = 0;       ///< Logical key + value bytes scanned from PrimarySubkey CF.
  uint64_t sst_bytes_after_flush = 0;    ///< Total SST bytes after post-run Flush.
  uint64_t live_bytes_after_flush = 0;   ///< Estimated live data bytes after post-run Flush.
  double space_amp_after_flush = 0.0;    ///< Post-flush space amp = sst_bytes_after_flush / logical_data_bytes.
  bool has_compact_space = false;        ///< True if full CompactRange space sampling was run.
  uint64_t sst_bytes_after_compact = 0;  ///< Total SST bytes after full CompactRange.
  uint64_t live_bytes_after_compact = 0; ///< Estimated live data bytes after full CompactRange.
  double space_amp_after_compact = 0.0;  ///< Post-compact space amp = sst_bytes_after_compact / logical_data_bytes.
  uint64_t peak_sst_bytes = 0;           ///< Peak SST bytes sampled every 10% progress and after Flush.

  // Page utilization metrics (collected on both backends after benchmark completion)
  bool has_bucket_util = false;
  uint64_t allocated_bucket_pages = 0;   ///< Number of persisted 'B'-prefixed records across all instances.
  uint64_t nonempty_buckets = 0;         ///< Total non-zero buckets across all 'B' records.
  double bucket_page_util = 0.0;         ///< Intra-page bucket utilization = nonempty_buckets * cell_bytes / allocated_bucket_value_bytes (NaN if 0).
  double bucket_payload_ratio = 0.0;     ///< Payload ratio including key overhead = nonempty_buckets * cell_bytes / allocated_bucket_kv_bytes (NaN if 0).
};

/**
 * @brief Per-case benchmark summary for cost vs. accuracy Pareto analysis.
 */
struct ExperimentResult {
  std::string case_id;             ///< Case ID (e.g., M1-M13, H1-H13).
  uint64_t commands_executed = 0;  ///< Total executed commands (including warmup).
  uint64_t measured_commands = 0;  ///< Measured commands after warmup.
  KVStats kv_stats;                ///< Logical KV stats (post-warmup).
  StorageMetrics storage_metrics;  ///< Real RocksDB storage metrics (post-warmup).
  AccuracyMetrics accuracy;        ///< Accuracy metrics over cumulative ground-truth counts.
};

namespace runner_detail {

inline double PercentileUs(std::vector<double> *samples, double p) {
  if (samples == nullptr || samples->empty()) return 0.0;
  size_t idx = static_cast<size_t>(std::ceil(p * static_cast<double>(samples->size()))) ;
  if (idx > 0) idx -= 1;
  if (idx >= samples->size()) idx = samples->size() - 1;
  std::nth_element(samples->begin(), samples->begin() + static_cast<std::ptrdiff_t>(idx), samples->end());
  return (*samples)[idx];
}

inline uint64_t SaturatingDelta(uint64_t end_val, uint64_t base_val) {
  return (end_val >= base_val) ? (end_val - base_val) : 0;
}

inline void PopulatePhysicalMetrics(const RocksDBStatsSnapshot &stats_base,
                                    const RocksDBStatsSnapshot &stats_end,
                                    const SpaceMetricsSnapshot &space,
                                    uint64_t sampled_peak_sst_bytes,
                                    uint64_t logical_write_bytes,
                                    StorageMetrics *out,
                                    uint32_t cell_bytes = 0) {
  if (out == nullptr) return;
  const uint64_t delta_hit = SaturatingDelta(stats_end.block_cache_hit, stats_base.block_cache_hit);
  const uint64_t delta_miss = SaturatingDelta(stats_end.block_cache_miss, stats_base.block_cache_miss);
  const uint64_t delta_compact = SaturatingDelta(stats_end.compact_write_bytes, stats_base.compact_write_bytes);
  const uint64_t delta_wal = SaturatingDelta(stats_end.wal_file_bytes, stats_base.wal_file_bytes);
  const uint64_t delta_flush = SaturatingDelta(stats_end.flush_write_bytes, stats_base.flush_write_bytes);

  const uint64_t total_cache_access = delta_hit + delta_miss;
  out->block_cache_hit_ratio =
      (total_cache_access > 0) ? (static_cast<double>(delta_hit) / static_cast<double>(total_cache_access)) : 0.0;
  out->compaction_write_bytes = delta_compact;

  out->has_rocksdb_stats = stats_base.valid && stats_end.valid;
  if (out->has_rocksdb_stats) {
    out->wal_bytes = delta_wal;
    out->flush_bytes = delta_flush;
    if (logical_write_bytes > 0) {
      out->write_amp = static_cast<double>(delta_wal + delta_flush + delta_compact) /
                       static_cast<double>(logical_write_bytes);
    }
  }

  out->has_space_metrics = space.valid;
  if (space.valid) {
    out->logical_data_bytes = space.logical_data_bytes;
    out->sst_bytes_after_flush = space.sst_bytes_after_flush;
    out->live_bytes_after_flush = space.live_bytes_after_flush;
    if (space.logical_data_bytes > 0) {
      out->space_amp_after_flush = static_cast<double>(space.sst_bytes_after_flush) /
                                   static_cast<double>(space.logical_data_bytes);
    }
    out->has_compact_space = space.has_compact_space;
    if (space.has_compact_space) {
      out->sst_bytes_after_compact = space.sst_bytes_after_compact;
      out->live_bytes_after_compact = space.live_bytes_after_compact;
      if (space.logical_data_bytes > 0) {
        out->space_amp_after_compact = static_cast<double>(space.sst_bytes_after_compact) /
                                       static_cast<double>(space.logical_data_bytes);
      }
    }
    out->peak_sst_bytes = std::max(sampled_peak_sst_bytes, space.sst_bytes_after_flush);
  }

  out->has_bucket_util = space.has_bucket_util;
  if (space.has_bucket_util) {
    out->allocated_bucket_pages = space.allocated_bucket_pages;
    out->nonempty_buckets = space.nonempty_buckets;
    const double nonempty_bytes =
        static_cast<double>(space.nonempty_buckets) * static_cast<double>(cell_bytes);
    if (space.allocated_bucket_value_bytes > 0) {
      out->bucket_page_util = nonempty_bytes / static_cast<double>(space.allocated_bucket_value_bytes);
    } else {
      out->bucket_page_util = std::numeric_limits<double>::quiet_NaN();
    }
    if (space.allocated_bucket_kv_bytes > 0) {
      out->bucket_payload_ratio = nonempty_bytes / static_cast<double>(space.allocated_bucket_kv_bytes);
    } else {
      out->bucket_payload_ratio = std::numeric_limits<double>::quiet_NaN();
    }
  }
}

}  // namespace runner_detail

/**
 * @brief Run a single algorithm + layout benchmark case (streaming interface with isolated storage).
 *
 * Isolation guarantees:
 * - In-memory mode creates fresh KvrocksKV and Rng per case;
 * - RocksDB mode creates an empty db_dir per case, opens engine::Storage via kvrocks.conf,
 *   and closes/deletes db_dir after snapshotting Statistics to prevent cross-case contamination;
 * - When opts.warmup_commands > 0, resets KVStats, latency samples, and RocksDB baseline after warmup.
 *
 * @tparam AlgoTpl Algorithm class template (CuckooCounter or HeavyKeeper).
 * @tparam BL Bucket layout policy.
 * @tparam HL Heap layout policy.
 * @tparam UseIndex Whether secondary index is enabled.
 * @tparam AlgoParams Algorithm parameter type (CCParams or HKParams).
 * @tparam Stream Streaming command source providing bool Next(TopKCommand*).
 */
template <template <class> class AlgoTpl,
          CellLayout BL,
          SlotLayout HL,
          bool UseIndex,
          class AlgoParams,
          class Stream>
ExperimentResult RunStream(std::string case_id,
                           Stream &stream,
                           const Geometry &geo,
                           const AlgoParams &params,
                           BL bl,
                           HL hl,
                           uint64_t seed,
                           const RunOptions &opts = {}) {
  const uint32_t num_inst = std::max<uint32_t>(1U, opts.num_instances);
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
  std::filesystem::path case_dir =
      opts.base_db_dir.empty() ? (std::filesystem::temp_directory_path() / ("topk_sim_" + case_id))
                               : (std::filesystem::path(opts.base_db_dir) / case_id);
  IsolatedStorageSession session(opts.kvrocks_conf_path, case_dir.string(), opts.keep_db_dir);
#else
  IsolatedStorageSession session(opts.kvrocks_conf_path, opts.base_db_dir, opts.keep_db_dir);
#endif

  // Multi-threaded path (num_threads > 1 with ZipfCommandStream): shard keys across threads on one engine::Storage
  if constexpr (std::same_as<Stream, ZipfCommandStream>) {
    if (opts.num_threads > 1) {
      const uint32_t num_threads = std::min<uint32_t>(opts.num_threads, num_inst);
      // 1. Main thread writes Metadata for all num_inst TopK keys
      {
        Rng reserve_rng(seed);
        TopKCommand reserve_cmd;
        reserve_cmd.type = CommandType::kReserve;
        for (uint32_t i = 0; i < num_inst; ++i) {
          std::string key_name = (num_inst == 1) ? "topk_sim_key" : ("topk_sim_key_" + std::to_string(i));
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
          KvrocksKV kv(session.storage(), session.ctx(), std::move(key_name), /*version=*/1);
#else
          KvrocksKV kv(std::move(key_name), /*version=*/1);
#endif
          using Store = TopKStore<KvrocksKV, BL, HL, UseIndex>;
          Store store(&kv, geo, bl, hl);
          AlgoTpl<Store> algo(&store, params, &reserve_rng);
          CommandReply reply;
          auto s = ExecuteTopK(reserve_cmd, kv, store, algo, &reply);
          if (!s.ok()) {
            throw std::runtime_error("ExecuteTopK(RESERVE) failed at case=" + case_id +
                                     " inst=" + std::to_string(i) + ": " + s.ToString());
          }
        }
      }

      const uint64_t total_main = stream.config().total_commands;
      const uint64_t base_cmds = total_main / num_threads;
      const uint64_t rem_cmds = total_main % num_threads;
      const uint64_t base_warmup = opts.warmup_commands / num_threads;
      const uint64_t rem_warmup = opts.warmup_commands % num_threads;

      struct WorkerOut {
        KVStats kv_stats;
        std::vector<double> latencies_us;
        uint64_t executed = 0;
        uint64_t measured = 0;
        uint64_t peak_sst_bytes = 0;
        ExactTopKOracle oracle0;
#ifndef TOPK_SIM_USE_ROCKSDB
        std::unique_ptr<KvrocksKV> inst0_kv;
        SpaceMetricsSnapshot bucket_util;
#endif
        std::exception_ptr err;
      };
      std::vector<WorkerOut> worker_outs(num_threads);

      // Warmup barrier: snapshot RocksDB baseline and start wall-clock timer once all threads finish warmup
      std::mutex bar_mu;
      std::condition_variable bar_cv;
      uint32_t bar_arrived = 0;
      RocksDBStatsSnapshot stats_base = session.SnapshotRocksDBStats();
      auto measure_t0 = std::chrono::steady_clock::now();

      auto sync_after_warmup = [&]() {
        std::unique_lock<std::mutex> lk(bar_mu);
        bar_arrived += 1;
        if (bar_arrived == num_threads) {
          stats_base = session.SnapshotRocksDBStats();
          measure_t0 = std::chrono::steady_clock::now();
          bar_cv.notify_all();
        } else {
          bar_cv.wait(lk, [&]() { return bar_arrived == num_threads; });
        }
      };

      std::vector<std::thread> threads;
      threads.reserve(num_threads);
      for (uint32_t tid = 0; tid < num_threads; ++tid) {
        const uint64_t t_cmds = base_cmds + (tid < rem_cmds ? 1ULL : 0ULL);
        const uint64_t t_warmup =
            std::min<uint64_t>(t_cmds, base_warmup + (tid < rem_warmup ? uint64_t{1} : uint64_t{0}));
        threads.emplace_back([&, tid, t_cmds, t_warmup]() {
          auto &out = worker_outs[tid];
          try {
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
            engine::Context thread_ctx(session.storage());
#endif
            std::vector<std::unique_ptr<KvrocksKV>> local_kvs;
            for (uint32_t k = tid; k < num_inst; k += num_threads) {
              std::string key_name = (num_inst == 1) ? "topk_sim_key" : ("topk_sim_key_" + std::to_string(k));
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
              local_kvs.push_back(std::make_unique<KvrocksKV>(session.storage(), &thread_ctx, std::move(key_name), /*version=*/1));
#else
              local_kvs.push_back(std::make_unique<KvrocksKV>(std::move(key_name), /*version=*/1));
#endif
            }
            const size_t local_count = local_kvs.size();
            ZipfCommandStream local_stream = stream.ForkForWorker(seed + 100003ULL * (tid + 1), t_cmds);
            Rng local_rng(seed ^ (0x9E3779B97F4A7C15ULL * (tid + 1)));
            Rng route_rng(seed ^ (0xBF58476D1CE4E5B9ULL * (tid + 1)));

            if (opts.collect_latency && t_cmds > t_warmup) {
              out.latencies_us.reserve(static_cast<size_t>(t_cmds - t_warmup));
            }

            bool warmup_done = (t_warmup == 0);
            if (warmup_done) {
              sync_after_warmup();
            }

            TopKCommand cmd;
            uint64_t main_exec = 0;
            const uint64_t t_measured_target = (t_cmds > t_warmup) ? (t_cmds - t_warmup) : 0;
            const uint64_t sst_sample_step =
                (tid == 0 && t_measured_target >= 10) ? (t_measured_target / 10) : 0;
            while (local_stream.Next(&cmd)) {
              const size_t local_idx =
                  (local_count == 1) ? 0U : static_cast<size_t>(route_rng.NextU64() % local_count);
              if (tid == 0 && local_idx == 0) {
                out.oracle0.Observe(cmd);
              }
              KvrocksKV &target_kv = *local_kvs[local_idx];
              using Store = TopKStore<KvrocksKV, BL, HL, UseIndex>;
              Store store(&target_kv, geo, bl, hl);
              AlgoTpl<Store> algo(&store, params, &local_rng);
              CommandReply reply;

              if (warmup_done && opts.collect_latency) {
                auto t0 = std::chrono::steady_clock::now();
                auto s = ExecuteTopK(cmd, target_kv, store, algo, &reply);
                auto t1 = std::chrono::steady_clock::now();
                if (!s.ok()) {
                  throw std::runtime_error("ExecuteTopK failed at case=" + case_id +
                                           " tid=" + std::to_string(tid) + ": " + s.ToString());
                }
                out.latencies_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
              } else {
                auto s = ExecuteTopK(cmd, target_kv, store, algo, &reply);
                if (!s.ok()) {
                  throw std::runtime_error("ExecuteTopK failed at case=" + case_id +
                                           " tid=" + std::to_string(tid) + ": " + s.ToString());
                }
              }

              out.executed += 1;
              if (!warmup_done) {
                main_exec += 1;
                if (main_exec >= t_warmup) {
                  for (auto &kv_ptr : local_kvs) kv_ptr->ResetStats();
                  out.latencies_us.clear();
                  warmup_done = true;
                  sync_after_warmup();
                }
              } else {
                out.measured += 1;
                if (sst_sample_step > 0 && (out.measured % sst_sample_step == 0)) {
                  uint64_t cur_sst = 0;
                  if (session.QueryCurrentSstBytes(&cur_sst)) {
                    out.peak_sst_bytes = std::max(out.peak_sst_bytes, cur_sst);
                  }
                }
              }
            }

            // Aggregate thread KVStats; defer sample key 0 final LIST until after stats_end to avoid polluting cache stats
            for (const auto &kv_ptr : local_kvs) {
              const auto &st = kv_ptr->stats();
              out.kv_stats.get_count += st.get_count;
              out.kv_stats.multiget_calls += st.multiget_calls;
              out.kv_stats.multiget_keys += st.multiget_keys;
              out.kv_stats.put_count += st.put_count;
              out.kv_stats.delete_count += st.delete_count;
              out.kv_stats.write_bytes += st.write_bytes;
            }
#ifndef TOPK_SIM_USE_ROCKSDB
            for (const auto &kv_ptr : local_kvs) {
              kv_ptr->AccumulateBucketUtil(geo.cell_bytes, &out.bucket_util);
            }
            if (tid == 0 && !local_kvs.empty()) {
              out.inst0_kv = std::move(local_kvs[0]);
            }
#endif
          } catch (...) {
            out.err = std::current_exception();
            // Advance barrier on warmup error so other threads do not deadlock
            {
              std::unique_lock<std::mutex> lk(bar_mu);
              if (bar_arrived < num_threads) {
                bar_arrived = num_threads;
                bar_cv.notify_all();
              }
            }
          }
        });
      }

      for (auto &th : threads) th.join();
      auto measure_t1 = std::chrono::steady_clock::now();

      for (const auto &wo : worker_outs) {
        if (wo.err) std::rethrow_exception(wo.err);
      }

      // Drain background compaction/flush before snapshotting so compaction_write_bytes is complete
      const bool bg_wait_ok = session.WaitForBackgroundCompactions();
      if (!bg_wait_ok) {
        std::cerr << "[WARNING] case=" << case_id
                  << ": WaitForBackgroundCompactions timed out; physical write stats may be incomplete.\n";
      }
      // Snapshot RocksDB Statistics before manual Flush/CompactRange and final LIST
      RocksDBStatsSnapshot stats_end = session.SnapshotRocksDBStats();
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
      (void)session.DumpRocksDBStats((case_dir / "rocksdb_stats.txt").string());
#endif
      // Fetch final LIST for sample key 0 after stats_end (excluded from latency, KVStats, and cache metrics)
      std::vector<std::pair<std::string, uint32_t>> inst0_list;
      {
        using Store = TopKStore<KvrocksKV, BL, HL, UseIndex>;
        Rng list_rng(seed);
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
        std::string key0_name = (num_inst == 1) ? "topk_sim_key" : "topk_sim_key_0";
        KvrocksKV inst0_kv(session.storage(), session.ctx(), std::move(key0_name), /*version=*/1);
        Store store(&inst0_kv, geo, bl, hl);
        AlgoTpl<Store> algo(&store, params, &list_rng);
        (void)algo.List(&inst0_list);
#else
        if (worker_outs[0].inst0_kv) {
          Store store(worker_outs[0].inst0_kv.get(), geo, bl, hl);
          AlgoTpl<Store> algo(&store, params, &list_rng);
          (void)algo.List(&inst0_list);
        }
#endif
      }
      // Collect post-Flush, optional post-CompactRange, and PrimarySubkey logical data bytes
      SpaceMetricsSnapshot space = session.CollectSpaceMetrics(opts.full_compact_for_space, geo.cell_bytes);
#ifndef TOPK_SIM_USE_ROCKSDB
      for (const auto &wo : worker_outs) {
        if (wo.bucket_util.has_bucket_util) {
          space.has_bucket_util = true;
          space.allocated_bucket_pages += wo.bucket_util.allocated_bucket_pages;
          space.nonempty_buckets += wo.bucket_util.nonempty_buckets;
          space.allocated_bucket_value_bytes += wo.bucket_util.allocated_bucket_value_bytes;
          space.allocated_bucket_kv_bytes += wo.bucket_util.allocated_bucket_kv_bytes;
        }
      }
#endif

      ExperimentResult res;
      res.case_id = std::move(case_id);
      res.commands_executed = 1;  // RESERVE
      std::vector<double> all_latencies;
      uint64_t sampled_peak_sst = 0;
      for (auto &wo : worker_outs) {
        res.commands_executed += wo.executed;
        res.measured_commands += wo.measured;
        sampled_peak_sst = std::max(sampled_peak_sst, wo.peak_sst_bytes);
        res.kv_stats.get_count += wo.kv_stats.get_count;
        res.kv_stats.multiget_calls += wo.kv_stats.multiget_calls;
        res.kv_stats.multiget_keys += wo.kv_stats.multiget_keys;
        res.kv_stats.put_count += wo.kv_stats.put_count;
        res.kv_stats.delete_count += wo.kv_stats.delete_count;
        res.kv_stats.write_bytes += wo.kv_stats.write_bytes;
        all_latencies.insert(all_latencies.end(), wo.latencies_us.begin(), wo.latencies_us.end());
      }
      if (opts.collect_latency && !all_latencies.empty()) {
        res.storage_metrics.p50_latency_us = runner_detail::PercentileUs(&all_latencies, 0.50);
        res.storage_metrics.p99_latency_us = runner_detail::PercentileUs(&all_latencies, 0.99);
      }
      double elapsed_sec = std::chrono::duration<double>(measure_t1 - measure_t0).count();
      if (elapsed_sec > 0.0) {
        res.storage_metrics.throughput_ops_sec = static_cast<double>(res.measured_commands) / elapsed_sec;
      }
      res.storage_metrics.bg_wait_timed_out = !bg_wait_ok;
      runner_detail::PopulatePhysicalMetrics(stats_base, stats_end, space, sampled_peak_sst,
                                             res.kv_stats.write_bytes, &res.storage_metrics, geo.cell_bytes);
      res.accuracy = worker_outs[0].oracle0.Evaluate(params.k, inst0_list);
      return res;
    }
  }

  std::vector<std::unique_ptr<KvrocksKV>> kvs;
  kvs.reserve(num_inst);
  for (uint32_t i = 0; i < num_inst; ++i) {
    std::string key_name = (num_inst == 1) ? "topk_sim_key" : ("topk_sim_key_" + std::to_string(i));
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
    kvs.push_back(std::make_unique<KvrocksKV>(session.storage(), session.ctx(), std::move(key_name), /*version=*/1));
#else
    kvs.push_back(std::make_unique<KvrocksKV>(std::move(key_name), /*version=*/1));
#endif
  }

  Rng rng(seed);
  Rng route_rng(seed ^ 0x9E3779B97F4A7C15ULL);
  ExactTopKOracle oracle;
  std::vector<std::pair<std::string, uint32_t>> last_list;
  std::vector<double> latencies_us;

  uint64_t executed = 0;
  uint64_t main_executed = 0;
  uint64_t measured = 0;
  uint64_t sampled_peak_sst = 0;
  uint64_t sst_sample_step = 0;
  if constexpr (std::same_as<Stream, ZipfCommandStream>) {
    const uint64_t total_main = stream.config().total_commands;
    const uint64_t measured_target = (total_main > opts.warmup_commands) ? (total_main - opts.warmup_commands) : 0;
    if (measured_target >= 10) {
      sst_sample_step = measured_target / 10;
    }
  }
  bool warmup_done = (opts.warmup_commands == 0);
  RocksDBStatsSnapshot stats_base = session.SnapshotRocksDBStats();

  TopKCommand cmd;
  while (stream.Next(&cmd)) {
    using Store = TopKStore<KvrocksKV, BL, HL, UseIndex>;
    if (cmd.type == CommandType::kReserve) {
      for (uint32_t i = 0; i < num_inst; ++i) {
        Store store(kvs[i].get(), geo, bl, hl);
        AlgoTpl<Store> algo(&store, params, &rng);
        CommandReply reply;
        auto s = ExecuteTopK(cmd, *kvs[i], store, algo, &reply);
        if (!s.ok()) {
          throw std::runtime_error("ExecuteTopK(RESERVE) failed at case=" + case_id +
                                   " inst=" + std::to_string(i) + ": " + s.ToString());
        }
      }
      executed += 1;
      continue;
    }

    const uint32_t inst = (num_inst == 1) ? 0U : static_cast<uint32_t>(route_rng.NextU64() % num_inst);
    if (inst == 0) {
      oracle.Observe(cmd);
    }

    KvrocksKV &target_kv = *kvs[inst];
    Store store(&target_kv, geo, bl, hl);
    AlgoTpl<Store> algo(&store, params, &rng);
    CommandReply reply;

    if (warmup_done && opts.collect_latency) {
      auto t0 = std::chrono::steady_clock::now();
      auto s = ExecuteTopK(cmd, target_kv, store, algo, &reply);
      auto t1 = std::chrono::steady_clock::now();
      if (!s.ok()) {
        throw std::runtime_error("ExecuteTopK failed at case=" + case_id +
                                 " cmd_idx=" + std::to_string(executed) + ": " + s.ToString());
      }
      double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
      latencies_us.push_back(us);
    } else {
      auto s = ExecuteTopK(cmd, target_kv, store, algo, &reply);
      if (!s.ok()) {
        throw std::runtime_error("ExecuteTopK failed at case=" + case_id +
                                 " cmd_idx=" + std::to_string(executed) + ": " + s.ToString());
      }
    }

    if (cmd.type == CommandType::kList && inst == 0) {
      last_list = std::move(reply.list_results);
    }
    executed += 1;

    if (!warmup_done) {
      main_executed += 1;
      if (main_executed >= opts.warmup_commands) {
        for (auto &kv_ptr : kvs) kv_ptr->ResetStats();
        latencies_us.clear();
        stats_base = session.SnapshotRocksDBStats();
        warmup_done = true;
      }
    } else {
      measured += 1;
      if (sst_sample_step > 0 && (measured % sst_sample_step == 0)) {
        uint64_t cur_sst = 0;
        if (session.QueryCurrentSstBytes(&cur_sst)) {
          sampled_peak_sst = std::max(sampled_peak_sst, cur_sst);
        }
      }
    }
  }

  // Aggregate KVStats and capture stats_end before fetching sample key 0 final LIST
  KVStats total_kv_stats;
  for (const auto &kv_ptr : kvs) {
    const auto &st = kv_ptr->stats();
    total_kv_stats.get_count += st.get_count;
    total_kv_stats.multiget_calls += st.multiget_calls;
    total_kv_stats.multiget_keys += st.multiget_keys;
    total_kv_stats.put_count += st.put_count;
    total_kv_stats.delete_count += st.delete_count;
    total_kv_stats.write_bytes += st.write_bytes;
  }

  // Drain background compaction/flush before snapshotting so compaction_write_bytes is complete
  const bool bg_wait_ok = session.WaitForBackgroundCompactions();
  if (!bg_wait_ok) {
    std::cerr << "[WARNING] case=" << case_id
              << ": WaitForBackgroundCompactions timed out; physical write stats may be incomplete.\n";
  }
  // Snapshot RocksDB Statistics before manual Flush/CompactRange and final LIST
  RocksDBStatsSnapshot stats_end = session.SnapshotRocksDBStats();
#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
  (void)session.DumpRocksDBStats((case_dir / "rocksdb_stats.txt").string());
#endif

  // In multi-instance mode, fetch final LIST for sample key 0 after stats_end for accuracy check
  if (num_inst > 1) {
    using Store = TopKStore<KvrocksKV, BL, HL, UseIndex>;
    Store store(kvs[0].get(), geo, bl, hl);
    AlgoTpl<Store> algo(&store, params, &rng);
    std::vector<std::pair<std::string, uint32_t>> inst0_list;
    auto s = algo.List(&inst0_list);
    if (s.ok()) {
      last_list = std::move(inst0_list);
    }
  }

  // Collect post-Flush, optional post-CompactRange, and PrimarySubkey logical data bytes
  SpaceMetricsSnapshot space = session.CollectSpaceMetrics(opts.full_compact_for_space, geo.cell_bytes);
#ifndef TOPK_SIM_USE_ROCKSDB
  for (const auto &kv_ptr : kvs) {
    kv_ptr->AccumulateBucketUtil(geo.cell_bytes, &space);
  }
#endif

  ExperimentResult res;
  res.case_id = std::move(case_id);
  res.commands_executed = executed;
  res.measured_commands = measured;
  res.kv_stats = total_kv_stats;
  if (opts.collect_latency && !latencies_us.empty()) {
    res.storage_metrics.p50_latency_us = runner_detail::PercentileUs(&latencies_us, 0.50);
    res.storage_metrics.p99_latency_us = runner_detail::PercentileUs(&latencies_us, 0.99);
  }
  res.storage_metrics.bg_wait_timed_out = !bg_wait_ok;
  runner_detail::PopulatePhysicalMetrics(stats_base, stats_end, space, sampled_peak_sst,
                                         res.kv_stats.write_bytes, &res.storage_metrics, geo.cell_bytes);
  res.accuracy = oracle.Evaluate(params.k, last_list);
  return res;
}

/**
 * @brief Run a single benchmark case over a static Trace (for unit tests and calibration).
 */
template <template <class> class AlgoTpl,
          CellLayout BL,
          SlotLayout HL,
          bool UseIndex,
          class AlgoParams>
ExperimentResult RunOne(std::string case_id,
                        const Trace &trace,
                        const Geometry &geo,
                        const AlgoParams &params,
                        BL bl,
                        HL hl,
                        uint64_t seed,
                        const RunOptions &opts = {}) {
  struct TraceStream {
    const Trace &t;
    size_t idx = 0;
    bool Next(TopKCommand *out) {
      if (idx >= t.commands.size()) return false;
      *out = t.commands[idx++];
      return true;
    }
  } stream{trace, 0};

  return RunStream<AlgoTpl, BL, HL, UseIndex>(
      std::move(case_id), stream, geo, params, bl, hl, seed, opts);
}

}  // namespace topk_sim
