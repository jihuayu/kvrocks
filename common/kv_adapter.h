/**
 * @file kv_adapter.h
 * @brief KV backend concept, KVStats accounting, isolated storage sessions, and embedded/in-memory KvrocksKV.
 *
 * - Without TOPK_SIM_USE_ROCKSDB: KvrocksKV uses an in-memory ordered map for fast logical validation and calibration.
 * - With TOPK_SIM_USE_ROCKSDB: IsolatedStorageSession creates an empty db_dir per case and opens real
 *   engine::Storage via kvrocks.conf, closing and cleaning up on destruction.
 */
#pragma once

#include <chrono>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/rocksdb_stub.h"

#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)
#include <rocksdb/statistics.h>

#include "config/config.h"
#include "storage/redis_metadata.h"
#include "storage/storage.h"
#endif

namespace topk_sim {

/// @brief Fixed Kvrocks InternalKey header size (1 B ns_len + 11 B "__namespace" + 4 B key_len + 8 B version = 24 B).
/// Keeps in-memory stub write_bytes byte-exact with real RocksDB InternalKey lengths.
inline constexpr uint64_t kRocksDBInternalKeyFixedOverhead = 24;

/**
 * @brief Logical KV operation statistics collected for the current TopK instance.
 */
struct KVStats {
  uint64_t get_count = 0;       ///< Point Get call count.
  uint64_t multiget_calls = 0;  ///< MultiGet batch call count.
  uint64_t multiget_keys = 0;   ///< Total keys requested via MultiGet.
  uint64_t put_count = 0;       ///< Put record count in WriteBatch.
  uint64_t delete_count = 0;    ///< Delete record count in WriteBatch.
  uint64_t write_bytes = 0;     ///< Total bytes committed to WriteBatch (Put: internal_key + value; Delete: internal_key).

  bool operator==(const KVStats &) const = default;
};

/**
 * @brief Single KV operation log entry for calibration verification.
 */
struct KVOpRecord {
  enum class Type { kGet, kMultiGet, kPut, kDelete };

  Type type = Type::kGet;
  std::vector<std::string> keys;  ///< Single key for Get/Put/Delete; key list for MultiGet.
  std::string value;              ///< Full value bytes (populated only for kPut).

  bool operator==(const KVOpRecord &) const = default;
};

/**
 * @brief RocksDB Statistics snapshot used to compute post-warmup cache hit ratio and physical write bytes.
 */
struct RocksDBStatsSnapshot {
  bool valid = false;
  uint64_t block_cache_hit = 0;
  uint64_t block_cache_miss = 0;
  uint64_t compact_write_bytes = 0;
  uint64_t wal_file_bytes = 0;
  uint64_t flush_write_bytes = 0;
};

/**
 * @brief RocksDB space metrics snapshot (post-Flush, optional post-CompactRange, and PrimarySubkey logical bytes).
 */
struct SpaceMetricsSnapshot {
  bool valid = false;
  uint64_t logical_data_bytes = 0;
  uint64_t sst_bytes_after_flush = 0;
  uint64_t live_bytes_after_flush = 0;
  bool has_compact_space = false;
  uint64_t sst_bytes_after_compact = 0;
  uint64_t live_bytes_after_compact = 0;
  bool has_bucket_util = false;
  uint64_t allocated_bucket_pages = 0;
  uint64_t nonempty_buckets = 0;
  uint64_t allocated_bucket_value_bytes = 0;
  uint64_t allocated_bucket_kv_bytes = 0;
};

/**
 * @brief Count non-zero fixed-size buckets within a single 'B' record (complete buckets only).
 */
inline uint64_t CountNonEmptyBuckets(std::string_view value, uint32_t cell_bytes) {
  if (cell_bytes == 0) return 0;
  const size_t stride = static_cast<size_t>(cell_bytes);
  const size_t num_buckets = value.size() / stride;
  uint64_t nonempty = 0;
  for (size_t i = 0; i < num_buckets; ++i) {
    const size_t base = i * stride;
    for (size_t j = 0; j < stride; ++j) {
      if (value[base + j] != '\0') {
        nonempty += 1;
        break;
      }
    }
  }
  return nonempty;
}

/**
 * @brief KVBackend concept: TopKStore depends only on these 6 I/O methods and stats().
 * @tparam KV Concrete KV adapter type.
 */
template <class KV>
concept KVBackend = requires(KV &kv,
                             typename KV::Batch &batch,
                             const std::string &subkey,
                             const std::string &value,
                             std::string *out_value,
                             const std::vector<std::string> &subkeys,
                             std::vector<std::string> *values,
                             std::vector<rocksdb::Status> *statuses) {
  typename KV::Batch;
  { kv.Get(subkey, out_value) } -> std::same_as<rocksdb::Status>;
  { kv.MultiGet(subkeys, values, statuses) } -> std::same_as<void>;
  { kv.NewBatch() } -> std::same_as<typename KV::Batch>;
  { kv.Put(batch, subkey, value) } -> std::same_as<rocksdb::Status>;
  { kv.Delete(batch, subkey) } -> std::same_as<rocksdb::Status>;
  { kv.Write(batch) } -> std::same_as<rocksdb::Status>;
  { kv.ReserveMetadata() } -> std::same_as<rocksdb::Status>;
  { kv.stats() } -> std::same_as<const KVStats &>;
};

#if defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)

/**
 * @brief RAII embedded Kvrocks storage session isolated per benchmark case.
 *
 * Eliminates cross-case warm keys, block cache residue, and background compaction interference:
 * - Recreates an empty db_dir on construction;
 * - Loads kvrocks.conf and overrides only db_dir;
 * - Releases Context and Storage (CloseDB) before removing temp db_dir on destruction.
 */
class IsolatedStorageSession {
 public:
  /**
   * @brief Open an isolated embedded engine::Storage instance.
   * @param conf_path Path to kvrocks.conf.
   * @param db_dir Case-specific DB directory.
   * @param keep_db_dir If true, retain db_dir after destruction for inspection.
   */
  IsolatedStorageSession(const std::string &conf_path,
                         std::string db_dir,
                         bool keep_db_dir = false)
      : db_dir_(std::move(db_dir)), keep_db_dir_(keep_db_dir) {
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
    std::filesystem::create_directories(db_dir_, ec);
    if (ec) {
      throw std::runtime_error("Failed to prepare db_dir " + db_dir_ + ": " + ec.message());
    }

    auto load_s = config_.Load(CLIOptions(conf_path));
    if (!load_s.IsOK()) {
      throw std::runtime_error("Failed to load kvrocks.conf (" + conf_path + "): " + load_s.Msg());
    }
    config_.db_dir = db_dir_;
    config_.dir = db_dir_;

    storage_ = std::make_unique<engine::Storage>(&config_);
    auto open_s = storage_->Open();
    if (!open_s.IsOK()) {
      throw std::runtime_error("Failed to open engine::Storage at " + db_dir_ + ": " + open_s.Msg());
    }
    ctx_ = std::make_unique<engine::Context>(storage_.get());
  }

  IsolatedStorageSession(const IsolatedStorageSession &) = delete;
  IsolatedStorageSession &operator=(const IsolatedStorageSession &) = delete;

  ~IsolatedStorageSession() {
    ctx_.reset();
    if (storage_) {
      storage_->CloseDB();
      storage_.reset();
    }
    if (!keep_db_dir_ && !db_dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(db_dir_, ec);
    }
  }

  engine::Storage *storage() { return storage_.get(); }
  engine::Context *ctx() { return ctx_.get(); }
  const std::string &db_dir() const { return db_dir_; }

  /**
   * @brief Snapshot cumulative RocksDB Statistics tickers for delta computation.
   */
  RocksDBStatsSnapshot SnapshotRocksDBStats() const {
    RocksDBStatsSnapshot snap;
    if (!storage_ || !storage_->GetDB()) return snap;
    auto stats = storage_->GetDB()->GetDBOptions().statistics;
    if (!stats) return snap;
    snap.valid = true;
    snap.block_cache_hit = stats->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_HIT);
    snap.block_cache_miss = stats->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_MISS);
    snap.compact_write_bytes = stats->getTickerCount(rocksdb::Tickers::COMPACT_WRITE_BYTES);
    snap.wal_file_bytes = stats->getTickerCount(rocksdb::Tickers::WAL_FILE_BYTES);
    snap.flush_write_bytes = stats->getTickerCount(rocksdb::Tickers::FLUSH_WRITE_BYTES);
    return snap;
  }

  /**
   * @brief Call RocksDB WaitForCompact to drain active and queued background compaction/flush jobs.
   * @param timeout Maximum wait duration.
   * @return True if all background jobs completed; false on timeout or error.
   */
  bool WaitForBackgroundCompactions(
      std::chrono::milliseconds timeout = std::chrono::seconds(60)) const {
    if (!storage_ || !storage_->GetDB()) return true;
    rocksdb::WaitForCompactOptions wait_opts;
    wait_opts.abort_on_pause = true;
    wait_opts.flush = false;
    wait_opts.wait_for_purge = false;
    wait_opts.close_db = false;
    wait_opts.timeout = std::chrono::duration_cast<std::chrono::microseconds>(timeout);
    auto s = storage_->GetDB()->WaitForCompact(wait_opts);
    return s.ok();
  }

  /**
   * @brief Read current total SST bytes of PrimarySubkey CF (for peak SST sampling).
   */
  bool QueryCurrentSstBytes(uint64_t *out_bytes) const {
    if (out_bytes == nullptr || !storage_ || !storage_->GetDB()) return false;
    auto *primary_cf = storage_->GetCFHandle(ColumnFamilyID::PrimarySubkey);
    if (primary_cf == nullptr) return false;
    return storage_->GetDB()->GetIntProperty(
        primary_cf, rocksdb::DB::Properties::kTotalSstFilesSize, out_bytes);
  }

  /**
   * @brief Collect PrimarySubkey CF physical SST size and logical data bytes after benchmark completion.
   *
   * Must be called after SnapshotRocksDBStats() so manual Flush/CompactRange do not pollute write stats.
   * @param run_full_compact If true, run full CompactRange after Flush and re-measure SST/live bytes.
   */
  SpaceMetricsSnapshot CollectSpaceMetrics(bool run_full_compact, uint32_t cell_bytes = 0) const {
    SpaceMetricsSnapshot snap;
    if (!storage_ || !storage_->GetDB()) return snap;
    auto *db = storage_->GetDB();
    auto *primary_cf = storage_->GetCFHandle(ColumnFamilyID::PrimarySubkey);
    if (primary_cf == nullptr) return snap;

    rocksdb::FlushOptions flush_opts;
    flush_opts.wait = true;
    auto fs = storage_->FlushMemTable(primary_cf, flush_opts);
    if (!fs.ok()) return snap;

    (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kTotalSstFilesSize,
                             &snap.sst_bytes_after_flush);
    (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kEstimateLiveDataSize,
                             &snap.live_bytes_after_flush);

    if (run_full_compact) {
      auto cs = storage_->Compact(primary_cf, nullptr, nullptr);
      if (cs.ok()) {
        (void)WaitForBackgroundCompactions();
        (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kTotalSstFilesSize,
                                 &snap.sst_bytes_after_compact);
        (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kEstimateLiveDataSize,
                                 &snap.live_bytes_after_compact);
        snap.has_compact_space = true;
      }
    }

    engine::Context scan_ctx(storage_.get());
    auto read_opts = scan_ctx.DefaultScanOptions();
    std::unique_ptr<rocksdb::Iterator> it(storage_->NewIterator(scan_ctx, read_opts, primary_cf));
    uint64_t logical_bytes = 0;
    uint64_t bucket_pages = 0;
    uint64_t nonempty_buckets = 0;
    uint64_t bucket_value_bytes = 0;
    uint64_t bucket_kv_bytes = 0;
    const bool slot_id_encoded = storage_->IsSlotIdEncoded();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      const uint64_t key_bytes = it->key().size();
      const uint64_t val_bytes = it->value().size();
      logical_bytes += key_bytes + val_bytes;
      if (cell_bytes > 0) {
        auto subkey = InternalKey(it->key(), slot_id_encoded).GetSubKey();
        if (!subkey.empty() && subkey[0] == 'B') {
          bucket_pages += 1;
          bucket_value_bytes += val_bytes;
          bucket_kv_bytes += key_bytes + val_bytes;
          nonempty_buckets += CountNonEmptyBuckets(it->value().ToStringView(), cell_bytes);
        }
      }
    }
    if (it->status().ok()) {
      snap.logical_data_bytes = logical_bytes;
      snap.valid = true;
      if (cell_bytes > 0) {
        snap.has_bucket_util = true;
        snap.allocated_bucket_pages = bucket_pages;
        snap.nonempty_buckets = nonempty_buckets;
        snap.allocated_bucket_value_bytes = bucket_value_bytes;
        snap.allocated_bucket_kv_bytes = bucket_kv_bytes;
      }
    }
    return snap;
  }

  /**
   * @brief Dump full RocksDB Statistics (all tickers and histograms) to a file.
   * @param out_path Output path (typically db_dir/rocksdb_stats.txt).
   * @return True on write success.
   */
  bool DumpRocksDBStats(const std::string &out_path) const {
    if (!storage_ || !storage_->GetDB()) return false;
    auto stats = storage_->GetDB()->GetDBOptions().statistics;
    if (!stats) return false;
    std::ofstream ofs(out_path);
    if (!ofs.is_open()) return false;
    ofs << stats->ToString();
    return true;
  }

 private:
  std::string db_dir_;
  bool keep_db_dir_ = false;
  Config config_;
  std::unique_ptr<engine::Storage> storage_;
  std::unique_ptr<engine::Context> ctx_;
};

/**
 * @brief Embedded Kvrocks storage adapter backed by real engine::Storage.
 *
 * @warning Point Get uses ctx_->GetReadOptions() and MultiGet uses ctx_->DefaultMultiGetOptions();
 *          do not use DefaultScanOptions().
 */
class KvrocksKV {
 public:
  struct BatchWrapper {
    explicit BatchWrapper(ObserverOrUniquePtr<rocksdb::WriteBatchBase> r) : raw(std::move(r)) {}
    ObserverOrUniquePtr<rocksdb::WriteBatchBase> raw;
    uint64_t pending_puts = 0;
    uint64_t pending_deletes = 0;
    uint64_t pending_write_bytes = 0;
    std::vector<KVOpRecord> pending_ops;
  };

  using Batch = std::unique_ptr<BatchWrapper>;

  KvrocksKV(engine::Storage *storage,
            engine::Context *ctx,
            std::string user_key,
            uint64_t version)
      : storage_(storage),
        ctx_(ctx),
        version_(version),
        slot_id_encoded_(storage != nullptr ? storage->IsSlotIdEncoded() : false),
        ns_key_(ComposeNamespaceKey(kDefaultNamespace, user_key, slot_id_encoded_)),
        default_cf_(storage != nullptr ? storage->GetCFHandle(ColumnFamilyID::PrimarySubkey) : nullptr) {}

  /**
   * @brief Write valid Metadata aligned with version_ to the metadata CF.
   *
   * Prevents Kvrocks SubKeyFilter from dropping subkeys as orphans during compaction.
   */
  rocksdb::Status ReserveMetadata() {
    if (storage_ == nullptr || ctx_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null storage or ctx");
    }
    auto *meta_cf = storage_->GetCFHandle(ColumnFamilyID::Metadata);
    if (meta_cf == nullptr) {
      return rocksdb::Status::InvalidArgument("null metadata cf");
    }
    Metadata meta(kRedisCuckooFilter, /*generate_version=*/false);
    meta.expire = 0;
    meta.version = version_;
    meta.size = 1;
    std::string encoded;
    meta.Encode(&encoded);

    auto batch = storage_->GetWriteBatchBase();
    auto s = batch->Put(meta_cf, ns_key_, encoded);
    if (!s.ok()) return s;
    return storage_->Write(*ctx_, storage_->DefaultWriteOptions(), batch->GetWriteBatch());
  }

  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kGet, {subkey}, {}});
    }
    std::string internal_key = EncodeSubKey(subkey);
    return storage_->Get(*ctx_, ctx_->GetReadOptions(), default_cf_, internal_key, value);
  }

  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kMultiGet, subkeys, {}});
    }

    std::vector<std::string> encoded_keys;
    std::vector<rocksdb::Slice> slices;
    encoded_keys.reserve(subkeys.size());
    slices.reserve(subkeys.size());
    for (const auto &sk : subkeys) {
      encoded_keys.push_back(EncodeSubKey(sk));
      slices.emplace_back(encoded_keys.back());
    }

    std::vector<rocksdb::PinnableSlice> pinned(subkeys.size());
    statuses->assign(subkeys.size(), rocksdb::Status::OK());
    storage_->MultiGet(*ctx_, ctx_->DefaultMultiGetOptions(), default_cf_, slices.size(),
                       slices.data(), pinned.data(), statuses->data());

    values->resize(subkeys.size());
    for (size_t i = 0; i < subkeys.size(); ++i) {
      if ((*statuses)[i].ok()) {
        (*values)[i].assign(pinned[i].data(), pinned[i].size());
      } else {
        (*values)[i].clear();
      }
    }
  }

  Batch NewBatch() {
    return std::make_unique<BatchWrapper>(storage_->GetWriteBatchBase());
  }

  rocksdb::Status Put(Batch &batch, const std::string &subkey, const std::string &value) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    std::string internal_key = EncodeSubKey(subkey);
    auto s = batch->raw->Put(default_cf_, internal_key, value);
    if (!s.ok()) return s;
    batch->pending_puts += 1;
    batch->pending_write_bytes += internal_key.size() + value.size();
    if (record_ops_) {
      batch->pending_ops.push_back(KVOpRecord{KVOpRecord::Type::kPut, {subkey}, value});
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status Delete(Batch &batch, const std::string &subkey) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    std::string internal_key = EncodeSubKey(subkey);
    auto s = batch->raw->Delete(default_cf_, internal_key);
    if (!s.ok()) return s;
    batch->pending_deletes += 1;
    batch->pending_write_bytes += internal_key.size();
    if (record_ops_) {
      batch->pending_ops.push_back(KVOpRecord{KVOpRecord::Type::kDelete, {subkey}, {}});
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status Write(Batch &batch) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    auto s = storage_->Write(*ctx_, storage_->DefaultWriteOptions(), batch->raw->GetWriteBatch());
    if (!s.ok()) return s;
    stats_.put_count += batch->pending_puts;
    stats_.delete_count += batch->pending_deletes;
    stats_.write_bytes += batch->pending_write_bytes;
    if (record_ops_) {
      op_log_.insert(op_log_.end(),
                     std::make_move_iterator(batch->pending_ops.begin()),
                     std::make_move_iterator(batch->pending_ops.end()));
    }
    batch->pending_puts = 0;
    batch->pending_deletes = 0;
    batch->pending_write_bytes = 0;
    batch->pending_ops.clear();
    return rocksdb::Status::OK();
  }

  const KVStats &stats() const { return stats_; }
  void ResetStats() { stats_ = {}; }
  void SetRecordOps(bool enable) { record_ops_ = enable; }
  const std::vector<KVOpRecord> &op_log() const { return op_log_; }
  void ClearOpLog() { op_log_.clear(); }

 private:
  std::string EncodeSubKey(const std::string &subkey) const {
    return InternalKey(ns_key_, subkey, version_, slot_id_encoded_).Encode();
  }

  engine::Storage *storage_ = nullptr;
  engine::Context *ctx_ = nullptr;
  uint64_t version_ = 0;
  bool slot_id_encoded_ = false;
  std::string ns_key_;
  rocksdb::ColumnFamilyHandle *default_cf_ = nullptr;
  KVStats stats_;
  bool record_ops_ = false;
  std::vector<KVOpRecord> op_log_;
};

#else

/**
 * @brief No-op session stub in in-memory mode to keep RunStream code paths uniform.
 */
class IsolatedStorageSession {
 public:
  IsolatedStorageSession(const std::string & /*conf_path*/,
                         std::string /*db_dir*/,
                         bool /*keep_db_dir*/ = false) {}

  RocksDBStatsSnapshot SnapshotRocksDBStats() const { return {}; }
  bool WaitForBackgroundCompactions(
      std::chrono::milliseconds /*timeout*/ = std::chrono::seconds(60)) const {
    return true;
  }
  bool QueryCurrentSstBytes(uint64_t * /*out_bytes*/) const { return false; }
  SpaceMetricsSnapshot CollectSpaceMetrics(bool /*run_full_compact*/, uint32_t /*cell_bytes*/ = 0) const {
    return {};
  }
  bool DumpRocksDBStats(const std::string & /*out_path*/) const { return false; }
};

/**
 * @brief In-memory key-value storage adapter for logical verification and calibration.
 */
class KvrocksKV {
 public:
  struct PendingWrite {
    bool is_delete = false;
    std::string subkey;
    std::string value;
  };

  class LocalBatch {
   public:
    std::vector<PendingWrite> ops;
  };

  /// @brief WriteBatch handle aligned with Kvrocks write path.
  using Batch = std::unique_ptr<LocalBatch>;

  KvrocksKV() = default;

  /**
   * @brief Bind a TopK instance namespace key and MVCC version.
   * @param ns_key Encoded top-level namespace key.
   * @param version Current MVCC version from metadata CF.
   */
  KvrocksKV(std::string ns_key, uint64_t version)
      : ns_key_(std::move(ns_key)), version_(version) {}

  /// @brief No-op in in-memory mode; returns OK.
  rocksdb::Status ReserveMetadata() { return rocksdb::Status::OK(); }

  /**
   * @brief Point lookup for a single subkey record.
   * @param subkey Prefixed subkey ('B' / 'H' / 'I' / 'V').
   * @param[out] value Output value bytes on hit.
   * @return OK on hit, NotFound if absent (interpreted as all-zero by upper layers).
   */
  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kGet, {subkey}, {}});
    }
    auto it = store_.find(subkey);
    if (it == store_.end()) {
      return rocksdb::Status::NotFound();
    }
    if (value != nullptr) {
      *value = it->second;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Batch point lookup for candidate page prefetch.
   * @param subkeys Deduplicated list of subkeys to read.
   * @param[out] values Output values matching subkeys.
   * @param[out] statuses Output statuses matching subkeys.
   */
  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kMultiGet, subkeys, {}});
    }
    values->assign(subkeys.size(), {});
    statuses->assign(subkeys.size(), rocksdb::Status::NotFound());
    for (size_t i = 0; i < subkeys.size(); ++i) {
      auto it = store_.find(subkeys[i]);
      if (it != store_.end()) {
        (*values)[i] = it->second;
        (*statuses)[i] = rocksdb::Status::OK();
      }
    }
  }

  /**
   * @brief Create an atomic WriteBatch for a single command.
   * @return New WriteBatch handle.
   */
  Batch NewBatch() { return std::make_unique<LocalBatch>(); }

  /**
   * @brief Append a Put record to the batch and account InternalKey + value write_bytes (byte-exact with RocksDB).
   * @param[in,out] batch Target WriteBatch.
   * @param subkey Prefixed subkey.
   * @param value Full record value bytes.
   * @return Batch status.
   */
  rocksdb::Status Put(Batch &batch, const std::string &subkey, const std::string &value) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    batch->ops.push_back(PendingWrite{false, subkey, value});
    return rocksdb::Status::OK();
  }

  /**
   * @brief Append a Delete record for cleared pages/slots or stale secondary index entries.
   * @param[in,out] batch Target WriteBatch.
   * @param subkey Prefixed subkey.
   * @return Batch status.
   */
  rocksdb::Status Delete(Batch &batch, const std::string &subkey) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    batch->ops.push_back(PendingWrite{true, subkey, {}});
    return rocksdb::Status::OK();
  }

  /**
   * @brief Atomically commit all dirty records for the command and update stats/log.
   * @param[in,out] batch WriteBatch to commit.
   * @return Commit status.
   */
  rocksdb::Status Write(Batch &batch) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    for (const auto &op : batch->ops) {
      if (op.is_delete) {
        stats_.delete_count += 1;
        stats_.write_bytes += kRocksDBInternalKeyFixedOverhead + ns_key_.size() + op.subkey.size();
        if (record_ops_) {
          op_log_.push_back(KVOpRecord{KVOpRecord::Type::kDelete, {op.subkey}, {}});
        }
        store_.erase(op.subkey);
      } else {
        stats_.put_count += 1;
        stats_.write_bytes += kRocksDBInternalKeyFixedOverhead + ns_key_.size() + op.subkey.size() + op.value.size();
        if (record_ops_) {
          op_log_.push_back(KVOpRecord{KVOpRecord::Type::kPut, {op.subkey}, op.value});
        }
        store_[op.subkey] = op.value;
      }
    }
    batch->ops.clear();
    return rocksdb::Status::OK();
  }

  /// @return Current cumulative KV operation stats.
  const KVStats &stats() const { return stats_; }

  /// @brief Reset stats counters (e.g., after warmup).
  void ResetStats() { stats_ = {}; }

  /// @brief Enable or disable operation logging.
  void SetRecordOps(bool enable) { record_ops_ = enable; }

  /// @return Recorded operation log entries.
  const std::vector<KVOpRecord> &op_log() const { return op_log_; }

  /// @brief Clear recorded operation log entries.
  void ClearOpLog() { op_log_.clear(); }

  /// @return In-memory store snapshot for byte-level verification.
  const std::map<std::string, std::string> &snapshot() const { return store_; }

  /**
   * @brief Collect read-only page utilization counts across all 'B'-prefixed records (matches RocksDB branch).
   */
  void AccumulateBucketUtil(uint32_t cell_bytes, SpaceMetricsSnapshot *out) const {
    if (out == nullptr || cell_bytes == 0) return;
    out->has_bucket_util = true;
    for (const auto &[subkey, value] : store_) {
      if (!subkey.empty() && subkey[0] == 'B') {
        const uint64_t key_bytes = kRocksDBInternalKeyFixedOverhead + ns_key_.size() + subkey.size();
        const uint64_t val_bytes = value.size();
        out->allocated_bucket_pages += 1;
        out->nonempty_buckets += CountNonEmptyBuckets(value, cell_bytes);
        out->allocated_bucket_value_bytes += val_bytes;
        out->allocated_bucket_kv_bytes += key_bytes + val_bytes;
      }
    }
  }

 private:
  std::string ns_key_;
  uint64_t version_ = 0;
  KVStats stats_;
  bool record_ops_ = false;
  std::vector<KVOpRecord> op_log_;
  std::map<std::string, std::string> store_;
};

#endif

static_assert(KVBackend<KvrocksKV>);

}  // namespace topk_sim
