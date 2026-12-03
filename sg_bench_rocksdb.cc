/**
 * @file sg_bench_rocksdb.cc
 * @brief Reproducible 7-suite head-to-head benchmark comparing SG-TopK against M10 (CC 16b4), M1, and H10 (HK d=7).
 *
 * Usage:
 *   ./sg_bench_rocksdb [--suite=all|1|2|3|4|5|6|7]
 */
#include <rocksdb/cache.h>
#include <rocksdb/db.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/statistics.h>
#include <rocksdb/status.h>
#include <rocksdb/table.h>
#include <rocksdb/write_batch.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "cc/cc_metadata.h"
#include "cc/cuckoo_counter.h"
#include "common/execute_topk.h"
#include "common/heap_fixed.h"
#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/topk_store.h"
#include "common/trace_runner.h"
#include "hk/heavy_keeper.h"
#include "hk/hk_metadata.h"
#include "sg/sg_topk.h"

namespace sg_bench {

using namespace topk_sim;

struct RocksEnvConfig {
  std::string db_dir;
  size_t block_cache_mb = 512;
  size_t write_buffer_mb = 32;
};

class RealRocksSession {
 public:
  explicit RealRocksSession(const RocksEnvConfig &cfg) : db_dir_(cfg.db_dir) {
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
    std::filesystem::create_directories(db_dir_, ec);

    stats_ = rocksdb::CreateDBStatistics();

    rocksdb::BlockBasedTableOptions table_opts;
    block_cache_ = rocksdb::NewLRUCache(cfg.block_cache_mb * 1024ULL * 1024ULL);
    table_opts.block_cache = block_cache_;
    table_opts.block_size = 16384;
    table_opts.cache_index_and_filter_blocks = true;
    table_opts.partition_filters = true;
    table_opts.index_type = rocksdb::BlockBasedTableOptions::IndexType::kTwoLevelIndexSearch;
    table_opts.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10, false));

    rocksdb::ColumnFamilyOptions cf_opts;
    cf_opts.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table_opts));
    cf_opts.write_buffer_size = cfg.write_buffer_mb * 1024ULL * 1024ULL;
    cf_opts.max_write_buffer_number = 4;
    cf_opts.min_write_buffer_number_to_merge = 1;
    cf_opts.target_file_size_base = 128ULL * 1024ULL * 1024ULL;
    cf_opts.level_compaction_dynamic_level_bytes = true;
    cf_opts.max_bytes_for_level_base = 256ULL * 1024ULL * 1024ULL;
    cf_opts.level0_file_num_compaction_trigger = 4;
    cf_opts.level0_slowdown_writes_trigger = 20;
    cf_opts.level0_stop_writes_trigger = 40;
    cf_opts.compression_per_level = {
        rocksdb::kNoCompression,
        rocksdb::kNoCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
    };

    rocksdb::DBOptions db_opts;
    db_opts.create_if_missing = true;
    db_opts.create_missing_column_families = true;
    db_opts.statistics = stats_;
    db_opts.max_background_jobs = 4;
    db_opts.max_subcompactions = 2;
    db_opts.max_open_files = 8096;
    db_opts.max_total_wal_size = 512ULL * 1024ULL * 1024ULL;
    db_opts.WAL_ttl_seconds = 0;
    db_opts.WAL_size_limit_MB = 0;
    db_opts.wal_compression = rocksdb::CompressionType::kNoCompression;
    db_opts.compaction_readahead_size = 2ULL * 1024ULL * 1024ULL;

    std::vector<rocksdb::ColumnFamilyDescriptor> cf_descs = {
        {rocksdb::kDefaultColumnFamilyName, cf_opts},
        {"metadata", cf_opts},
    };
    rocksdb::DB *raw_db = nullptr;
    auto s = rocksdb::DB::Open(db_opts, db_dir_, cf_descs, &handles_, &raw_db);
    if (!s.ok()) {
      throw std::runtime_error("Failed to open RocksDB: " + s.ToString());
    }
    db_.reset(raw_db);
  }

  ~RealRocksSession() {
    for (auto *h : handles_) {
      if (h != nullptr) db_->DestroyColumnFamilyHandle(h);
    }
    handles_.clear();
    db_.reset();
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
  }

  rocksdb::DB *db() { return db_.get(); }
  rocksdb::ColumnFamilyHandle *subkey_cf() { return handles_[0]; }
  rocksdb::ColumnFamilyHandle *meta_cf() { return handles_[1]; }

  struct TickerSnap {
    uint64_t wal_bytes = 0;
    uint64_t flush_bytes = 0;
    uint64_t compact_bytes = 0;
    uint64_t cache_hit = 0;
    uint64_t cache_miss = 0;
  };

  TickerSnap Snapshot() const {
    TickerSnap t;
    t.wal_bytes = stats_->getTickerCount(rocksdb::Tickers::WAL_FILE_BYTES);
    t.flush_bytes = stats_->getTickerCount(rocksdb::Tickers::FLUSH_WRITE_BYTES);
    t.compact_bytes = stats_->getTickerCount(rocksdb::Tickers::COMPACT_WRITE_BYTES);
    t.cache_hit = stats_->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_HIT);
    t.cache_miss = stats_->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_MISS);
    return t;
  }

  void DrainCompactions() {
    for (int iter = 0; iter < 2000; ++iter) {
      uint64_t rc = 0, rf = 0, cp = 0;
      db_->GetIntProperty(subkey_cf(), "rocksdb.num-running-compactions", &rc);
      db_->GetIntProperty(subkey_cf(), "rocksdb.num-running-flushes", &rf);
      db_->GetIntProperty(subkey_cf(), "rocksdb.compaction-pending", &cp);
      if (rc == 0 && rf == 0 && cp == 0) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  struct SpaceSnap {
    uint64_t sst_compact_bytes = 0;
    uint64_t allocated_b_pages = 0;
  };

  SpaceSnap FlushAndCompact() {
    rocksdb::FlushOptions fopts;
    fopts.wait = true;
    db_->Flush(fopts, subkey_cf());
    db_->Flush(fopts, meta_cf());
    rocksdb::CompactRangeOptions copts;
    db_->CompactRange(copts, subkey_cf(), nullptr, nullptr);
    DrainCompactions();

    SpaceSnap sp;
    db_->GetIntProperty(subkey_cf(), "rocksdb.total-sst-files-size", &sp.sst_compact_bytes);

    std::unique_ptr<rocksdb::Iterator> it(db_->NewIterator(rocksdb::ReadOptions(), subkey_cf()));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      rocksdb::Slice k = it->key();
      if (k.size() > 16) {
        uint32_t klen = (uint32_t(uint8_t(k[12])) << 24) | (uint32_t(uint8_t(k[13])) << 16) |
                        (uint32_t(uint8_t(k[14])) << 8) | uint32_t(uint8_t(k[15]));
        size_t sub_off = 16 + klen + 8;
        if (sub_off < k.size() && k[sub_off] == 'B') {
          sp.allocated_b_pages += 1;
        }
      }
    }
    return sp;
  }

 private:
  std::string db_dir_;
  std::shared_ptr<rocksdb::Statistics> stats_;
  std::shared_ptr<rocksdb::Cache> block_cache_;
  std::vector<rocksdb::ColumnFamilyHandle *> handles_;
  std::unique_ptr<rocksdb::DB> db_;
};

class RealRocksKV {
 public:
  struct RBatch {
    rocksdb::WriteBatch wb;
    uint64_t puts = 0;
    uint64_t dels = 0;
    uint64_t wbytes = 0;
  };
  using Batch = std::unique_ptr<RBatch>;

  RealRocksKV(RealRocksSession *sess, std::string user_key, uint64_t version)
      : sess_(sess), user_key_(std::move(user_key)), version_(version) {
    ikey_prefix_.reserve(24 + user_key_.size());
    ikey_prefix_.push_back(static_cast<char>(11));
    ikey_prefix_.append("__namespace", 11);
    uint32_t klen = static_cast<uint32_t>(user_key_.size());
    for (int s = 24; s >= 0; s -= 8) ikey_prefix_.push_back(static_cast<char>((klen >> s) & 0xFF));
    ikey_prefix_.append(user_key_);
    for (int s = 56; s >= 0; s -= 8) ikey_prefix_.push_back(static_cast<char>((version_ >> s) & 0xFF));

    mkey_.reserve(12 + user_key_.size());
    mkey_.push_back(static_cast<char>(11));
    mkey_.append("__namespace", 11);
    mkey_.append(user_key_);
  }

  rocksdb::Status ReserveMetadata() {
    std::string meta_val(SGMetadata::kEncodedSize, '\x01');
    return sess_->db()->Put(rocksdb::WriteOptions(), sess_->meta_cf(), mkey_, meta_val);
  }

  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    return sess_->db()->Get(rocksdb::ReadOptions(), sess_->subkey_cf(), EncodeSubKey(subkey), value);
  }

  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    const size_t n = subkeys.size();
    std::vector<std::string> ikeys(n);
    std::vector<rocksdb::Slice> slices(n);
    for (size_t i = 0; i < n; ++i) {
      ikeys[i] = EncodeSubKey(subkeys[i]);
      slices[i] = rocksdb::Slice(ikeys[i]);
    }
    std::vector<rocksdb::PinnableSlice> pinned(n);
    statuses->assign(n, rocksdb::Status::OK());
    sess_->db()->MultiGet(rocksdb::ReadOptions(), sess_->subkey_cf(), n,
                          slices.data(), pinned.data(), statuses->data());
    values->resize(n);
    for (size_t i = 0; i < n; ++i) {
      if ((*statuses)[i].ok()) (*values)[i].assign(pinned[i].data(), pinned[i].size());
      else (*values)[i].clear();
    }
  }

  Batch NewBatch() { return std::make_unique<RBatch>(); }

  rocksdb::Status Put(Batch &batch, const std::string &subkey, const std::string &value) {
    std::string ikey = EncodeSubKey(subkey);
    auto s = batch->wb.Put(sess_->subkey_cf(), ikey, value);
    if (!s.ok()) return s;
    batch->puts += 1;
    batch->wbytes += ikey.size() + value.size();
    return rocksdb::Status::OK();
  }

  rocksdb::Status Delete(Batch &batch, const std::string &subkey) {
    std::string ikey = EncodeSubKey(subkey);
    auto s = batch->wb.Delete(sess_->subkey_cf(), ikey);
    if (!s.ok()) return s;
    batch->dels += 1;
    batch->wbytes += ikey.size();
    return rocksdb::Status::OK();
  }

  rocksdb::Status Write(Batch &batch) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    if (batch->wb.Count() == 0) return rocksdb::Status::OK();
    auto s = sess_->db()->Write(rocksdb::WriteOptions(), &batch->wb);
    if (!s.ok()) return s;
    stats_.put_count += batch->puts;
    stats_.delete_count += batch->dels;
    stats_.write_bytes += batch->wbytes;
    batch->wb.Clear();
    batch->puts = 0;
    batch->dels = 0;
    batch->wbytes = 0;
    return rocksdb::Status::OK();
  }

  const KVStats &stats() const { return stats_; }
  void ResetStats() { stats_ = {}; }

 private:
  std::string EncodeSubKey(const std::string &subkey) const {
    std::string out;
    out.reserve(ikey_prefix_.size() + subkey.size());
    out.append(ikey_prefix_);
    out.append(subkey);
    return out;
  }

  RealRocksSession *sess_;
  std::string user_key_;
  uint64_t version_;
  std::string ikey_prefix_;
  std::string mkey_;
  KVStats stats_;
};

static_assert(KVBackend<RealRocksKV>);

enum class AlgoKind { kSGTopK, kM10_16b4, kM1_16b4, kH10 };

const char *AlgoName(AlgoKind k) {
  switch (k) {
    case AlgoKind::kSGTopK: return "SG-TopK";
    case AlgoKind::kM10_16b4: return "M10(CC-16b4)";
    case AlgoKind::kM1_16b4: return "M1(CC-Blob)";
    case AlgoKind::kH10: return "H10(HK-d7)";
  }
  return "?";
}

CCParams BuildCC(uint32_t k, uint64_t budget) {
  CCParams p;
  p.k = k;
  p.bucket_encoding = CCBucketEncoding::k16B_4Entries_16b;
  uint64_t max_w = budget / 32ULL;
  if (max_w < 1) max_w = 1;
  p.w = static_cast<uint32_t>(std::bit_floor(max_w));
  p.epsilon = 0.01;
  p.delta = 10;
  p.maxloop = 0;
  p.page_size = 512;
  return p;
}

HKParams BuildHK(uint32_t k, uint64_t budget) {
  HKParams p;
  p.k = k;
  p.depth = 7;
  uint64_t w = budget / 56ULL;
  p.width = static_cast<uint32_t>(w > 0 ? w : 1);
  p.decay = 0.9;
  p.page_size = 512;
  return p;
}

template <KVBackend KV>
void DispatchCmd(AlgoKind kind, const TopKCommand &cmd, KV &kv,
                 const CCParams &ccp, const HKParams &hkp, const SGParams &sgp,
                 const SGDecayTable &lut, Rng &rng, CommandReply *reply) {
  switch (kind) {
    case AlgoKind::kSGTopK: {
      SGTopK<KV> sg(&kv, sgp, &rng, &lut);
      sg.ExecuteCommand(cmd, reply);
      break;
    }
    case AlgoKind::kM10_16b4: {
      TopKStore<KV, BucketPageLayout, HeapFixedLayout, false> store(
          &kv, ccp.ToGeometry(), BucketPageLayout{512}, HeapFixedLayout{8});
      CuckooCounter<decltype(store)> algo(&store, ccp, &rng);
      ExecuteTopK(cmd, kv, store, algo, reply);
      break;
    }
    case AlgoKind::kM1_16b4: {
      TopKStore<KV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, ccp.ToGeometry(), BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<decltype(store)> algo(&store, ccp, &rng);
      ExecuteTopK(cmd, kv, store, algo, reply);
      break;
    }
    case AlgoKind::kH10: {
      TopKStore<KV, BucketPageLayout, HeapFixedLayout, false> store(
          &kv, hkp.ToGeometry(), BucketPageLayout{512}, HeapFixedLayout{4});
      HeavyKeeper<decltype(store)> algo(&store, hkp, &rng);
      ExecuteTopK(cmd, kv, store, algo, reply);
      break;
    }
  }
}

double Percentile(std::vector<double> &v, double p) {
  if (v.empty()) return 0.0;
  size_t idx = static_cast<size_t>(std::ceil(p * static_cast<double>(v.size()))) - 1;
  if (idx >= v.size()) idx = v.size() - 1;
  std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(idx), v.end());
  return v[idx];
}

struct MemMetrics {
  double recall = 0;
  double are = 0;
  double write_mib = 0;
};

MemMetrics RunMemCase(AlgoKind kind, uint64_t cmds, uint32_t univ, double alpha,
                      uint32_t ilen, uint64_t budget, uint32_t k, bool rh, uint64_t seed = 42) {
  WorkloadConfig wcfg;
  wcfg.total_commands = cmds;
  wcfg.universe_size = univ;
  wcfg.zipf_alpha = alpha;
  wcfg.item_len = ilen;
  wcfg.workload_seed = seed;
  if (rh) {
    wcfg.add_ratio = 0.10; wcfg.query_ratio = 0.40; wcfg.count_ratio = 0.10; wcfg.list_ratio = 0.40;
  } else {
    wcfg.add_ratio = 0.90; wcfg.query_ratio = 0.05; wcfg.count_ratio = 0.04; wcfg.list_ratio = 0.01;
  }

  ZipfCommandStream stream(wcfg);
  ExactTopKOracle oracle;
  KvrocksKV kv("bench_key", 1);
  Rng rng(seed);
  auto ccp = BuildCC(k, budget);
  auto hkp = BuildHK(k, budget);
  auto sgp = SGParams::FromExactBudget(k, budget, 0.9, 0x243F6A8885A308D3ULL);
  SGDecayTable lut(sgp.decay);

  DispatchCmd(kind, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);
  TopKCommand cmd;
  while (stream.Next(&cmd)) {
    oracle.Observe(cmd);
    DispatchCmd(kind, cmd, kv, ccp, hkp, sgp, lut, rng, nullptr);
  }
  CommandReply lrep;
  DispatchCmd(kind, TopKCommand{CommandType::kList, {}, {}}, kv, ccp, hkp, sgp, lut, rng, &lrep);
  auto acc = oracle.Evaluate(k, lrep.list_results);
  return MemMetrics{acc.recall, acc.are, kv.stats().write_bytes / (1024.0 * 1024.0)};
}

struct RocksMetrics {
  double wal_mib = 0;
  double flush_mib = 0;
  double compact_mib = 0;
  double write_amp = 0;
  double cache_hit_pct = 0;
  double sst_kib = 0;
  uint64_t b_pages = 0;
  double p50_us = 0;
  double p99_us = 0;
  double recall = 0;
  double are = 0;
};

RocksMetrics RunRocksSingle(AlgoKind kind, uint64_t cmds, uint64_t warmup,
                            uint32_t univ, double alpha, uint32_t ilen,
                            uint64_t budget, uint32_t k, bool rh,
                            bool full_compact, uint64_t seed = 42) {
  RocksEnvConfig ecfg{"./run_rdb_single_" + std::to_string(int(kind)), 512, 32};
  RealRocksSession sess(ecfg);
  RealRocksKV kv(&sess, "topk_single", 1);

  WorkloadConfig wcfg;
  wcfg.total_commands = warmup + cmds;
  wcfg.universe_size = univ;
  wcfg.zipf_alpha = alpha;
  wcfg.item_len = ilen;
  wcfg.workload_seed = seed;
  if (rh) {
    wcfg.add_ratio = 0.10; wcfg.query_ratio = 0.40; wcfg.count_ratio = 0.10; wcfg.list_ratio = 0.40;
  } else {
    wcfg.add_ratio = 0.90; wcfg.query_ratio = 0.05; wcfg.count_ratio = 0.04; wcfg.list_ratio = 0.01;
  }

  ZipfCommandStream stream(wcfg);
  ExactTopKOracle oracle;
  Rng rng(seed);
  auto ccp = BuildCC(k, budget);
  auto hkp = BuildHK(k, budget);
  auto sgp = SGParams::FromExactBudget(k, budget, 0.9, 0x243F6A8885A308D3ULL);
  SGDecayTable lut(sgp.decay);

  DispatchCmd(kind, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);
  TopKCommand cmd;
  uint64_t idx = 0;
  RealRocksSession::TickerSnap snap0;
  std::vector<double> lats;
  lats.reserve(cmds);

  while (stream.Next(&cmd)) {
    oracle.Observe(cmd);
    if (idx == warmup) {
      sess.DrainCompactions();
      snap0 = sess.Snapshot();
      kv.ResetStats();
    }
    if (idx >= warmup) {
      auto c0 = std::chrono::steady_clock::now();
      DispatchCmd(kind, cmd, kv, ccp, hkp, sgp, lut, rng, nullptr);
      auto c1 = std::chrono::steady_clock::now();
      lats.push_back(std::chrono::duration<double, std::micro>(c1 - c0).count());
    } else {
      DispatchCmd(kind, cmd, kv, ccp, hkp, sgp, lut, rng, nullptr);
    }
    ++idx;
  }
  sess.DrainCompactions();
  auto snap1 = sess.Snapshot();

  CommandReply lrep;
  DispatchCmd(kind, TopKCommand{CommandType::kList, {}, {}}, kv, ccp, hkp, sgp, lut, rng, &lrep);
  auto acc = oracle.Evaluate(k, lrep.list_results);

  RocksMetrics rm;
  uint64_t d_wal = snap1.wal_bytes - snap0.wal_bytes;
  uint64_t d_fl = snap1.flush_bytes - snap0.flush_bytes;
  uint64_t d_cp = snap1.compact_bytes - snap0.compact_bytes;
  rm.wal_mib = d_wal / (1024.0 * 1024.0);
  rm.flush_mib = d_fl / (1024.0 * 1024.0);
  rm.compact_mib = d_cp / (1024.0 * 1024.0);
  rm.write_amp = d_wal > 0 ? double(d_wal + d_fl + d_cp) / double(d_wal) : 1.0;
  rm.p50_us = Percentile(lats, 0.50);
  rm.p99_us = Percentile(lats, 0.99);
  rm.recall = acc.recall;
  rm.are = acc.are;
  if (full_compact) {
    auto sp = sess.FlushAndCompact();
    rm.sst_kib = sp.sst_compact_bytes / 1024.0;
    rm.b_pages = sp.allocated_b_pages;
  }
  return rm;
}

RocksMetrics RunRocksMulti(AlgoKind kind, uint32_t instances, uint32_t threads,
                           size_t cache_mb, size_t wb_mb,
                           uint64_t total_cmds, uint64_t warmup_cmds,
                           uint32_t univ, double alpha, uint32_t ilen,
                           uint64_t budget, uint32_t k, bool full_compact, uint64_t seed = 42) {
  RocksEnvConfig ecfg{"./run_rdb_multi_" + std::to_string(int(kind)), cache_mb, wb_mb};
  RealRocksSession sess(ecfg);

  auto ccp = BuildCC(k, budget);
  auto hkp = BuildHK(k, budget);
  auto sgp = SGParams::FromExactBudget(k, budget, 0.9, 0x243F6A8885A308D3ULL);
  SGDecayTable lut(sgp.decay);

  struct InstState {
    std::mutex mu;
    std::unique_ptr<RealRocksKV> kv;
    Rng rng;
    InstState(RealRocksSession *s, const std::string &name, uint64_t v, uint64_t sd)
        : kv(std::make_unique<RealRocksKV>(s, name, v)), rng(sd) {}
  };

  std::vector<std::unique_ptr<InstState>> insts;
  insts.reserve(instances);
  TopKCommand rsv{CommandType::kReserve, {}, {}};
  for (uint32_t i = 0; i < instances; ++i) {
    insts.push_back(std::make_unique<InstState>(
        &sess, "topk_inst_" + std::to_string(i), i + 1, seed + i * 1315423911ULL));
    DispatchCmd(kind, rsv, *insts[i]->kv, ccp, hkp, sgp, lut, insts[i]->rng, nullptr);
  }

  WorkloadConfig wcfg;
  wcfg.universe_size = univ;
  wcfg.zipf_alpha = alpha;
  wcfg.item_len = ilen;
  wcfg.add_ratio = 0.90; wcfg.query_ratio = 0.05; wcfg.count_ratio = 0.04; wcfg.list_ratio = 0.01;

  if (warmup_cmds > 0) {
    std::vector<std::thread> wthreads;
    uint64_t per_t = warmup_cmds / threads;
    for (uint32_t t = 0; t < threads; ++t) {
      wthreads.emplace_back([&, t]() {
        WorkloadConfig lw = wcfg;
        lw.total_commands = per_t;
        lw.workload_seed = seed + 1000 + t;
        ZipfCommandStream st(lw);
        std::mt19937_64 krng(seed + 777 + t);
        TopKCommand cmd;
        while (st.Next(&cmd)) {
          uint32_t id = static_cast<uint32_t>(krng() % instances);
          std::lock_guard<std::mutex> lk(insts[id]->mu);
          DispatchCmd(kind, cmd, *insts[id]->kv, ccp, hkp, sgp, lut, insts[id]->rng, nullptr);
        }
      });
    }
    for (auto &th : wthreads) th.join();
    sess.DrainCompactions();
  }

  auto snap0 = sess.Snapshot();
  std::vector<std::vector<double>> thread_lats(threads);
  std::vector<std::thread> mthreads;
  uint64_t per_t = total_cmds / threads;
  for (uint32_t t = 0; t < threads; ++t) {
    thread_lats[t].reserve(per_t);
    mthreads.emplace_back([&, t]() {
      WorkloadConfig lw = wcfg;
      lw.total_commands = per_t;
      lw.workload_seed = seed + 5000 + t;
      ZipfCommandStream st(lw);
      std::mt19937_64 krng(seed + 9999 + t);
      TopKCommand cmd;
      while (st.Next(&cmd)) {
        uint32_t id = static_cast<uint32_t>(krng() % instances);
        auto c0 = std::chrono::steady_clock::now();
        {
          std::lock_guard<std::mutex> lk(insts[id]->mu);
          DispatchCmd(kind, cmd, *insts[id]->kv, ccp, hkp, sgp, lut, insts[id]->rng, nullptr);
        }
        auto c1 = std::chrono::steady_clock::now();
        thread_lats[t].push_back(std::chrono::duration<double, std::micro>(c1 - c0).count());
      }
    });
  }
  for (auto &th : mthreads) th.join();
  sess.DrainCompactions();
  auto snap1 = sess.Snapshot();

  std::vector<double> all_lats;
  for (auto &tl : thread_lats) all_lats.insert(all_lats.end(), tl.begin(), tl.end());

  RocksMetrics rm;
  uint64_t d_wal = snap1.wal_bytes - snap0.wal_bytes;
  uint64_t d_fl = snap1.flush_bytes - snap0.flush_bytes;
  uint64_t d_cp = snap1.compact_bytes - snap0.compact_bytes;
  rm.wal_mib = d_wal / (1024.0 * 1024.0);
  rm.flush_mib = d_fl / (1024.0 * 1024.0);
  rm.compact_mib = d_cp / (1024.0 * 1024.0);
  rm.write_amp = d_wal > 0 ? double(d_wal + d_fl + d_cp) / double(d_wal) : 1.0;
  uint64_t hits = snap1.cache_hit - snap0.cache_hit;
  uint64_t misses = snap1.cache_miss - snap0.cache_miss;
  rm.cache_hit_pct = (hits + misses) > 0 ? 100.0 * double(hits) / double(hits + misses) : 100.0;
  rm.p50_us = Percentile(all_lats, 0.50);
  rm.p99_us = Percentile(all_lats, 0.99);
  if (full_compact) {
    auto sp = sess.FlushAndCompact();
    rm.sst_kib = sp.sst_compact_bytes / 1024.0;
    rm.b_pages = sp.allocated_b_pages;
  }
  return rm;
}

}  // namespace sg_bench

int main(int argc, char **argv) {
  using namespace sg_bench;
  using namespace topk_sim;

  std::string suite = "all";
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.rfind("--suite=", 0) == 0) suite = a.substr(8);
  }
  auto want = [&](const char *id) { return suite == "all" || suite == id; };

  if (want("1")) {
    std::cout << "=== SUITE 1: 20-Point Accuracy Grid (SipHash-2-4 + Compact 'D') ===\n";
    int psg = 0, pm10 = 0, ph10 = 0;
    for (uint64_t b : {512ULL, 4096ULL, 16384ULL, 65536ULL, 262144ULL}) {
      for (uint32_t u : {10000U, 100000U, 500000U, 1000000U}) {
        auto rsg = RunMemCase(AlgoKind::kSGTopK, 200000, u, 1.0, 13, b, 100, false);
        auto rm10 = RunMemCase(AlgoKind::kM10_16b4, 200000, u, 1.0, 13, b, 100, false);
        auto rh10 = RunMemCase(AlgoKind::kH10, 200000, u, 1.0, 13, b, 100, false);
        if (rsg.recall >= 0.98 && rsg.are <= 0.05) ++psg;
        if (rm10.recall >= 0.98 && rm10.are <= 0.05) ++pm10;
        if (rh10.recall >= 0.98 && rh10.are <= 0.05) ++ph10;
      }
    }
    std::cout << "Pass count: SG-TopK=" << psg << "/20 | M10=" << pm10 << "/20 | H10=" << ph10 << "/20\n";
  }

  if (want("2")) {
    std::cout << "=== SUITE 2: Skewness & 2M High-Count Stress ===\n";
    for (double a : {0.6, 1.0, 1.4}) {
      auto rsg = RunMemCase(AlgoKind::kSGTopK, 200000, 1000000, a, 13, 65536, 100, false);
      auto rm10 = RunMemCase(AlgoKind::kM10_16b4, 200000, 1000000, a, 13, 65536, 100, false);
      std::cout << "U=1M a=" << a << " | SG=" << rsg.recall << "/" << rsg.are << " (" << rsg.write_mib << "MiB)"
                << " | M10=" << rm10.recall << "/" << rm10.are << " (" << rm10.write_mib << "MiB)\n";
    }
  }

  if (want("3")) {
    std::cout << "=== SUITE 3: Single-Instance Real RocksDB P1..P6 ===\n";
    for (auto [name, k, ilen] : std::vector<std::tuple<const char *, uint32_t, uint32_t>>{
             {"P1_wh", 10, 13}, {"P2_wh", 100, 13}, {"P3_wh", 100, 128}, {"P5_wh", 1000, 13}, {"P6_wh", 1000, 256}}) {
      auto rsg = RunRocksSingle(AlgoKind::kSGTopK, 200000, 20000, 100000, 1.0, ilen, 65536, k, false, true);
      std::cout << name << " SG-TopK: WAL=" << rsg.wal_mib << "MiB SST=" << rsg.sst_kib
                << "KiB P50=" << rsg.p50_us << "us P99=" << rsg.p99_us << "us Rec=" << rsg.recall << "\n";
    }
  }

  if (want("4")) {
    std::cout << "=== SUITE 4: Multi-Instance Deep Cache Penetration (Q_cache=4.0) ===\n";
    for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kM1_16b4, AlgoKind::kH10}) {
      auto rm = RunRocksMulti(ak, 500, 2, 8, 2, 250000, 25000, 100000, 1.0, 64, 65536, 100, false, 42);
      std::cout << AlgoName(ak) << ": WAL=" << rm.wal_mib << "MiB Flush=" << rm.flush_mib
                << "MiB Compact=" << rm.compact_mib << "MiB CacheHit=" << rm.cache_hit_pct
                << "% P50=" << rm.p50_us << "us P99=" << rm.p99_us << "us\n";
    }
  }

  if (want("5")) {
    std::cout << "=== SUITE 5: 2,000 Sparse Cold Keys (Compact 'D' + Cold-Start Short-Circuit) ===\n";
    for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kM1_16b4, AlgoKind::kH10}) {
      auto rm = RunRocksMulti(ak, 2000, 2, 64, 16, 100000, 0, 100000, 1.0, 64, 65536, 100, true, 42);
      std::cout << std::left << std::setw(13) << AlgoName(ak)
                << " | WAL=" << std::fixed << std::setprecision(2) << rm.wal_mib << "MiB"
                << " Flush=" << rm.flush_mib << "MiB"
                << " SST_cp=" << (rm.sst_kib / 1024.0) << "MiB"
                << " BPages=" << rm.b_pages
                << " P50=" << std::setprecision(1) << rm.p50_us << "us P99=" << rm.p99_us << "us\n";
    }
  }

  if (want("6")) {
    std::cout << "=== SUITE 6: Hotspot Drift & Time-Bucket Rotation ===\n";
    WorkloadConfig wc1; wc1.total_commands = 200000; wc1.universe_size = 50000; wc1.zipf_alpha = 1.1;
    wc1.item_len = 24; wc1.add_ratio = 1.0; wc1.query_ratio = 0; wc1.count_ratio = 0; wc1.list_ratio = 0; wc1.workload_seed = 111;
    WorkloadConfig wc2 = wc1; wc2.workload_seed = 222;
    for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
      KvrocksKV kv1("w1", 1), kv2("w2", 2);
      Rng rng(42);
      auto ccp = BuildCC(100, 65536); auto hkp = BuildHK(100, 65536);
      auto sgp = SGParams::FromExactBudget(100, 65536); SGDecayTable lut(0.9);
      DispatchCmd(ak, TopKCommand{CommandType::kReserve, {}, {}}, kv1, ccp, hkp, sgp, lut, rng, nullptr);
      DispatchCmd(ak, TopKCommand{CommandType::kReserve, {}, {}}, kv2, ccp, hkp, sgp, lut, rng, nullptr);
      ZipfCommandStream s1(wc1), s2(wc2);
      ExactTopKOracle orc;
      TopKCommand cmd;
      while (s1.Next(&cmd)) { for (auto &it : cmd.items) it = "E1_" + it; DispatchCmd(ak, cmd, kv1, ccp, hkp, sgp, lut, rng, nullptr); }
      while (s2.Next(&cmd)) { for (auto &it : cmd.items) it = "E2_" + it; orc.Observe(cmd); DispatchCmd(ak, cmd, kv2, ccp, hkp, sgp, lut, rng, nullptr); }
      CommandReply lrep;
      DispatchCmd(ak, TopKCommand{CommandType::kList, {}, {}}, kv2, ccp, hkp, sgp, lut, rng, &lrep);
      auto acc = orc.Evaluate(100, lrep.list_results);
      std::cout << AlgoName(ak) << " WindowRotation: Recall=" << acc.recall
                << " WAL=" << ((kv1.stats().write_bytes + kv2.stats().write_bytes) / (1024.0 * 1024.0)) << "MiB\n";
    }
  }

  if (want("7")) {
    std::cout << "=== SUITE 7: Variadic Batch ADD/INCRBY & 16GiB WAL Survival ===\n";
    for (uint32_t k : {100U, 1000U}) {
      for (uint32_t bsz : {1U, 50U}) {
        WorkloadConfig wc; wc.total_commands = 150000; wc.universe_size = 100000; wc.zipf_alpha = 1.0;
        wc.item_len = 64; wc.add_ratio = 0.85; wc.incrby_ratio = 0.15; wc.incrby_max = 100;
        wc.query_ratio = 0; wc.count_ratio = 0; wc.list_ratio = 0; wc.workload_seed = 42;
        for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
          RocksEnvConfig ecfg{"./run_rdb_batch_" + std::to_string(int(ak)), 256, 32};
          RealRocksSession sess(ecfg);
          RealRocksKV kv(&sess, "batch_topk", 1);
          Rng rng(42);
          auto ccp = BuildCC(k, 65536); auto hkp = BuildHK(k, 65536);
          auto sgp = SGParams::FromExactBudget(k, 65536); SGDecayTable lut(0.9);
          DispatchCmd(ak, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);
          ZipfCommandStream stream(wc);
          auto snap0 = sess.Snapshot();
          auto t0 = std::chrono::steady_clock::now();
          uint64_t wire = 0, fed = 0;
          TopKCommand sc, bc; bc.type = CommandType::kIncrBy;
          while (stream.Next(&sc)) {
            if ((sc.type != CommandType::kAdd && sc.type != CommandType::kIncrBy) || sc.items.empty()) continue;
            uint32_t inc = (sc.type == CommandType::kIncrBy && !sc.increments.empty()) ? sc.increments[0] : 1U;
            bc.items.push_back(std::move(sc.items[0])); bc.increments.push_back(inc); ++fed;
            if (bc.items.size() == bsz) {
              wire += 36 + bsz * 76;
              DispatchCmd(ak, bc, kv, ccp, hkp, sgp, lut, rng, nullptr);
              bc.items.clear(); bc.increments.clear();
            }
          }
          if (!bc.items.empty()) {
            wire += 36 + bc.items.size() * 76;
            DispatchCmd(ak, bc, kv, ccp, hkp, sgp, lut, rng, nullptr);
          }
          sess.DrainCompactions();
          auto t1 = std::chrono::steady_clock::now();
          auto snap1 = sess.Snapshot();
          uint64_t wb = snap1.wal_bytes - snap0.wal_bytes;
          double mins = (16384.0 / ((double(wb) / double(fed) * 20000.0) / (1024.0 * 1024.0))) / 60.0;
          double kops = (double(fed) / std::chrono::duration<double>(t1 - t0).count()) / 1000.0;
          std::cout << "k=" << k << " B=" << bsz << " " << AlgoName(ak)
                    << ": WAL=" << (wb / 1048576.0) << "MiB ReplAmp=" << (double(wb) / double(wire))
                    << "x Window=" << mins << "min Tput=" << kops << "K/s\n";
        }
      }
    }
  }
  return 0;
}
