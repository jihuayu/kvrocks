/**
 * @file sg_topk.h
 * @brief Separated-Guarded Set-Associative TopK (SG-TopK) storage & algorithm implementation.
 *
 * Four-segment PrimarySubkey layout optimized for write-heavy streams and WAL replication:
 * - 'D' (Compact Hot Directory): [occupied:4B][min_slot:4B][min_count:4B][fp64 * slot_span]
 *   Rewritten only on Top-k membership change or when the unique min_slot itself increments.
 * - 'H' + BE32(hpage_id) (Hot Counter Pages, 512 B = 128 x uint32_t exact counts):
 *   Hot hits update only 1 512 B 'H' page and bypass 'B' completely.
 * - 'V' + BE32(slot_id) (Cold Raw Item Strings, at most k records):
 *   Written only on Top-k admission/replacement; read only on eviction reply or TOPK.LIST.
 * - 'B' + BE32(bpage_id) (Cold 7-Slot Set-Associative Decay Pages, 512 B = 16 x 32 B buckets):
 *   Each 32 B bucket is naturally 2/4-byte aligned: [fp16*7: 14B][cnt16*5: 10B][cnt32*2: 8B].
 *   Cold long-tail collisions that do not trigger exponential decay perform zero writes.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/execute_topk.h"
#include "common/kv_adapter.h"
#include "common/rocksdb_stub.h"
#include "sg/sg_metadata.h"

namespace topk_sim {

class Rng;

namespace sg_detail {

inline constexpr char kDirSubKeyPrefix = 'D';

inline std::string MakeSubKey32(char prefix, uint32_t id) {
  std::string s(5, '\0');
  s[0] = prefix;
  PutBE32(reinterpret_cast<uint8_t *>(&s[1]), id);
  return s;
}

inline uint16_t DeriveColdFp16(uint64_t h64) {
  return static_cast<uint16_t>((h64 >> 32) % 65535ULL + 1ULL);
}

/**
 * @brief Naturally 2/4-byte aligned 32-byte 7-slot cold sketch bucket.
 *
 * Layout:
 * - Bytes 0..13  (14 B): uint16_t fp[0..6]  (0 = empty)
 * - Bytes 14..23 (10 B): uint16_t cnt_lo[0..4] (max 65,535)
 * - Bytes 24..31  (8 B): uint32_t cnt_hi[0..1] (slots 5..6, max 4,294,967,295)
 */
struct ColdBucket32B {
  static constexpr size_t kNumSlots = 7;
  static constexpr size_t kEncodedBytes = 32;

  uint16_t fp[kNumSlots]{};
  uint32_t cnt[kNumSlots]{};

  void Decode(const uint8_t *p) {
    for (size_t i = 0; i < kNumSlots; ++i) fp[i] = GetBE16(p + i * 2);
    for (size_t i = 0; i < 5; ++i) cnt[i] = (fp[i] != 0) ? GetBE16(p + 14 + i * 2) : 0U;
    for (size_t i = 5; i < kNumSlots; ++i) {
      cnt[i] = (fp[i] != 0) ? GetBE32(p + 24 + (i - 5) * 4) : 0U;
    }
  }

  void Encode(uint8_t *p) const {
    for (size_t i = 0; i < kNumSlots; ++i) PutBE16(p + i * 2, fp[i]);
    for (size_t i = 0; i < 5; ++i) {
      PutBE16(p + 14 + i * 2, static_cast<uint16_t>((fp[i] != 0) ? std::min(cnt[i], 65535U) : 0U));
    }
    for (size_t i = 5; i < kNumSlots; ++i) {
      PutBE32(p + 24 + (i - 5) * 4, (fp[i] != 0) ? cnt[i] : 0U);
    }
  }
};

}  // namespace sg_detail

/**
 * @brief Precomputed decay probability table shared across commands for the same decay factor.
 */
class SGDecayTable {
 public:
  explicit SGDecayTable(double decay = 0.9, size_t table_size = 8192)
      : decay_(decay), table_(table_size) {
    for (size_t i = 0; i < table_size; ++i) {
      table_[i] = std::pow(decay, static_cast<double>(i));
    }
  }

  double Prob(uint32_t count) const {
    if (count < table_.size()) return table_[count];
    return std::pow(decay_, static_cast<double>(count));
  }

 private:
  double decay_;
  std::vector<double> table_;
};

/**
 * @brief Per-command SG-TopK executor maintaining in-command page caches for 'D', 'H', 'B', and 'V'.
 */
template <KVBackend KV>
class SGTopK {
 public:
  static constexpr uint32_t kCountsPerHPage = 128;  // 128 * 4 B = 512 B

  SGTopK(KV *kv, const SGParams &params, Rng *rng, const SGDecayTable *decay_table = nullptr)
      : kv_(kv), params_(params), rng_(rng), decay_table_(decay_table) {}

  uint32_t BucketsPerBPage() const {
    return std::max<uint32_t>(1U, params_.page_size / SGParams::kColdBucketBytes);
  }

  uint32_t NumHPages() const {
    return (params_.k + kCountsPerHPage - 1U) / kCountsPerHPage;
  }

  rocksdb::Status Add(rocksdb::Slice item, std::optional<std::string> *expelled) {
    return IncrBy(item, 1U, expelled);
  }

  rocksdb::Status IncrBy(rocksdb::Slice item, uint32_t inc, std::optional<std::string> *expelled) {
    if (expelled != nullptr) expelled->reset();
    auto st = ValidateReady();
    if (!st.ok()) return st;
    if (inc == 0) return rocksdb::Status::OK();

    st = EnsureDirLoaded();
    if (!st.ok()) return st;

    return UpdateItem(std::string_view(item.data(), item.size()), inc, expelled);
  }

  rocksdb::Status Query(rocksdb::Slice item, bool *in_topk) {
    if (in_topk != nullptr) *in_topk = false;
    auto st = ValidateReady();
    if (!st.ok()) return st;

    st = EnsureDirLoaded();
    if (!st.ok()) return st;

    const uint64_t fp64 = sg_detail::SipHash24(item.data(), item.size(), params_.hash_seed);
    const uint32_t limit = std::min<uint32_t>(params_.k, static_cast<uint32_t>(dir_.fps.size()));
    for (uint32_t i = 0; i < limit; ++i) {
      if (dir_.fps[i] == fp64) {
        if (in_topk != nullptr) *in_topk = true;
        return rocksdb::Status::OK();
      }
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status Count(rocksdb::Slice item, uint32_t *count) {
    if (count != nullptr) *count = 0;
    auto st = ValidateReady();
    if (!st.ok()) return st;

    st = EnsureDirLoaded();
    if (!st.ok()) return st;

    const uint64_t fp64 = sg_detail::SipHash24(item.data(), item.size(), params_.hash_seed);
    const uint32_t limit = std::min<uint32_t>(params_.k, static_cast<uint32_t>(dir_.fps.size()));
    for (uint32_t i = 0; i < limit; ++i) {
      if (dir_.fps[i] == fp64) {
        HPageEntry *hp = nullptr;
        st = EnsureHPageLoaded(i / kCountsPerHPage, &hp);
        if (!st.ok()) return st;
        if (count != nullptr) *count = hp->cnts[i % kCountsPerHPage];
        return rocksdb::Status::OK();
      }
    }

    uint32_t cold_est = 0;
    st = ReadColdCount(fp64, &cold_est);
    if (!st.ok()) return st;
    if (count != nullptr) *count = cold_est;
    return rocksdb::Status::OK();
  }

  rocksdb::Status List(std::vector<std::pair<std::string, uint32_t>> *out) {
    if (out != nullptr) out->clear();
    auto st = ValidateReady();
    if (!st.ok()) return st;

    st = EnsureDirLoaded();
    if (!st.ok()) return st;
    st = EnsureAllHPagesLoaded();
    if (!st.ok()) return st;

    std::vector<uint32_t> occ;
    std::vector<uint32_t> missing_v;
    const uint32_t limit = std::min<uint32_t>(params_.k, static_cast<uint32_t>(dir_.fps.size()));
    occ.reserve(limit);
    for (uint32_t i = 0; i < limit; ++i) {
      if (dir_.fps[i] != 0) {
        occ.push_back(i);
        if (v_cache_.find(i) == v_cache_.end()) missing_v.push_back(i);
      }
    }

    if (missing_v.size() == 1) {
      std::string val;
      auto s = kv_->Get(sg_detail::MakeSubKey32('V', missing_v[0]), &val);
      if (s.IsNotFound()) return rocksdb::Status::Corruption("missing SG-TopK 'V' record");
      if (!s.ok()) return s;
      v_cache_.emplace(missing_v[0], VEntry{std::move(val), false});
    } else if (missing_v.size() > 1) {
      std::vector<std::string> keys(missing_v.size());
      for (size_t j = 0; j < missing_v.size(); ++j) {
        keys[j] = sg_detail::MakeSubKey32('V', missing_v[j]);
      }
      std::vector<std::string> vals;
      std::vector<rocksdb::Status> sts;
      kv_->MultiGet(keys, &vals, &sts);
      for (size_t j = 0; j < missing_v.size(); ++j) {
        if (sts[j].IsNotFound()) return rocksdb::Status::Corruption("missing SG-TopK 'V' record");
        if (!sts[j].ok()) return sts[j];
        v_cache_.emplace(missing_v[j], VEntry{std::move(vals[j]), false});
      }
    }

    if (out != nullptr) {
      out->reserve(occ.size());
      for (uint32_t s : occ) {
        uint32_t c = h_pages_[s / kCountsPerHPage].cnts[s % kCountsPerHPage];
        out->emplace_back(v_cache_[s].val, c);
      }
      std::sort(out->begin(), out->end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
      });
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Stage all dirty records into the caller's WriteBatch.
   */
  rocksdb::Status FlushTo(typename KV::Batch &batch) {
    if (dir_.dirty) {
      // Compact prefix encoding: serialize only the active slot prefix [0 .. fps.size()-1].
      const uint32_t span = static_cast<uint32_t>(dir_.fps.size());
      std::string raw(12 + span * 8, '\0');
      auto *ptr = reinterpret_cast<uint8_t *>(raw.data());
      sg_detail::PutBE32(ptr, dir_.occupied);
      sg_detail::PutBE32(ptr + 4, dir_.min_slot);
      sg_detail::PutBE32(ptr + 8, dir_.min_count);
      for (uint32_t i = 0; i < span; ++i) {
        sg_detail::PutBE64(ptr + 12 + i * 8, dir_.fps[i]);
      }
      auto s = kv_->Put(batch, std::string(1, sg_detail::kDirSubKeyPrefix), raw);
      if (!s.ok()) return s;
    }

    for (const auto &[hp_id, hp] : h_pages_) {
      if (!hp.dirty) continue;
      std::string raw(hp.cnts.size() * 4, '\0');
      auto *ptr = reinterpret_cast<uint8_t *>(raw.data());
      for (size_t i = 0; i < hp.cnts.size(); ++i) {
        sg_detail::PutBE32(ptr + i * 4, hp.cnts[i]);
      }
      auto s = kv_->Put(batch, sg_detail::MakeSubKey32('H', hp_id), raw);
      if (!s.ok()) return s;
    }

    for (const auto &[slot, ve] : v_cache_) {
      if (!ve.dirty) continue;
      auto s = kv_->Put(batch, sg_detail::MakeSubKey32('V', slot), ve.val);
      if (!s.ok()) return s;
    }

    for (const auto &[bp_id, bp] : b_pages_) {
      if (!bp.dirty) continue;
      bool all_zero = std::all_of(bp.raw.begin(), bp.raw.end(), [](char c) { return c == '\0'; });
      if (all_zero) {
        if (bp.exists) {
          auto s = kv_->Delete(batch, sg_detail::MakeSubKey32('B', bp_id));
          if (!s.ok()) return s;
        }
      } else {
        auto s = kv_->Put(batch, sg_detail::MakeSubKey32('B', bp_id), bp.raw);
        if (!s.ok()) return s;
      }
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Unified command dispatcher matching ExecuteTopK semantics.
   */
  rocksdb::Status ExecuteCommand(const TopKCommand &cmd, CommandReply *reply) {
    switch (cmd.type) {
      case CommandType::kReserve:
        return kv_->ReserveMetadata();
      case CommandType::kInfo:
        return rocksdb::Status::OK();
      case CommandType::kAdd: {
        for (const auto &item : cmd.items) {
          std::optional<std::string> expelled;
          auto s = Add(item, &expelled);
          if (!s.ok()) return s;
          if (reply != nullptr) reply->expelled.push_back(std::move(expelled));
        }
        auto batch = kv_->NewBatch();
        auto s = FlushTo(batch);
        if (!s.ok()) return s;
        return kv_->Write(batch);
      }
      case CommandType::kIncrBy: {
        for (size_t i = 0; i < cmd.items.size(); ++i) {
          uint32_t inc = (i < cmd.increments.size()) ? cmd.increments[i] : 1U;
          std::optional<std::string> expelled;
          auto s = IncrBy(cmd.items[i], inc, &expelled);
          if (!s.ok()) return s;
          if (reply != nullptr) reply->expelled.push_back(std::move(expelled));
        }
        auto batch = kv_->NewBatch();
        auto s = FlushTo(batch);
        if (!s.ok()) return s;
        return kv_->Write(batch);
      }
      case CommandType::kQuery: {
        for (const auto &item : cmd.items) {
          bool in_topk = false;
          auto s = Query(item, &in_topk);
          if (!s.ok()) return s;
          if (reply != nullptr) reply->query_results.push_back(in_topk);
        }
        return rocksdb::Status::OK();
      }
      case CommandType::kCount: {
        for (const auto &item : cmd.items) {
          uint32_t cnt = 0;
          auto s = Count(item, &cnt);
          if (!s.ok()) return s;
          if (reply != nullptr) reply->count_results.push_back(cnt);
        }
        return rocksdb::Status::OK();
      }
      case CommandType::kList: {
        std::vector<std::pair<std::string, uint32_t>> out;
        auto s = List(&out);
        if (!s.ok()) return s;
        if (reply != nullptr) reply->list_results = std::move(out);
        return rocksdb::Status::OK();
      }
    }
    return rocksdb::Status::InvalidArgument("unknown TopK command");
  }

 private:
  struct DirData {
    bool loaded = false;
    bool dirty = false;
    uint32_t occupied = 0;
    uint32_t min_slot = 0;
    uint32_t min_count = 0;
    std::vector<uint64_t> fps;
  };
  struct HPageEntry {
    std::vector<uint32_t> cnts;
    bool dirty = false;
  };
  struct BPageEntry {
    std::string raw;
    bool exists = false;
    bool dirty = false;
  };
  struct VEntry {
    std::string val;
    bool dirty = false;
  };

  rocksdb::Status ValidateReady() const {
    if (kv_ == nullptr) return rocksdb::Status::InvalidArgument("null KV backend");
    if (!params_.IsValid()) return rocksdb::Status::InvalidArgument("invalid SGParams");
    return rocksdb::Status::OK();
  }

  double DecayProb(uint32_t count) const {
    if (decay_table_ != nullptr) return decay_table_->Prob(count);
    return std::pow(params_.decay, static_cast<double>(count));
  }

  template <class R = Rng>
  double NextRandUnit() {
    if (rng_ == nullptr) return 0.5;
    return static_cast<R *>(rng_)->NextUnitDouble();
  }

  rocksdb::Status EnsureDirLoaded() {
    if (dir_.loaded) return rocksdb::Status::OK();
    dir_.loaded = true;
    std::string raw;
    auto s = kv_->Get(std::string(1, sg_detail::kDirSubKeyPrefix), &raw);
    if (s.IsNotFound()) return rocksdb::Status::OK();
    if (!s.ok()) return s;
    if (raw.size() < 12 || ((raw.size() - 12) % 8) != 0) {
      return rocksdb::Status::Corruption("corrupted SG-TopK 'D' directory");
    }
    const uint32_t span = static_cast<uint32_t>((raw.size() - 12) / 8);
    if (span > params_.k) {
      return rocksdb::Status::Corruption("SG-TopK 'D' span exceeds k");
    }
    const auto *ptr = reinterpret_cast<const uint8_t *>(raw.data());
    dir_.occupied = sg_detail::GetBE32(ptr);
    dir_.min_slot = sg_detail::GetBE32(ptr + 4);
    dir_.min_count = sg_detail::GetBE32(ptr + 8);
    dir_.fps.resize(span);
    for (uint32_t i = 0; i < span; ++i) {
      dir_.fps[i] = sg_detail::GetBE64(ptr + 12 + i * 8);
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status EnsureHPageLoaded(uint32_t hp, HPageEntry **out) {
    auto it = h_pages_.find(hp);
    if (it != h_pages_.end()) {
      *out = &it->second;
      return rocksdb::Status::OK();
    }
    const uint32_t base = hp * kCountsPerHPage;
    const uint32_t n = std::min<uint32_t>(kCountsPerHPage, params_.k - base);
    HPageEntry entry;
    entry.cnts.assign(n, 0U);
    std::string raw;
    auto s = kv_->Get(sg_detail::MakeSubKey32('H', hp), &raw);
    if (s.ok()) {
      if (raw.size() > n * 4 || (raw.size() % 4) != 0) {
        return rocksdb::Status::Corruption("invalid SG-TopK 'H' page size");
      }
      const auto *ptr = reinterpret_cast<const uint8_t *>(raw.data());
      const size_t cnt = raw.size() / 4;
      for (size_t i = 0; i < cnt; ++i) entry.cnts[i] = sg_detail::GetBE32(ptr + i * 4);
    } else if (!s.IsNotFound()) {
      return s;
    }
    auto [ins, _] = h_pages_.emplace(hp, std::move(entry));
    *out = &ins->second;
    return rocksdb::Status::OK();
  }

  rocksdb::Status EnsureAllHPagesLoaded() {
    const uint32_t active_slots = static_cast<uint32_t>(dir_.fps.size());
    const uint32_t np = (active_slots + kCountsPerHPage - 1U) / kCountsPerHPage;
    std::vector<uint32_t> missing;
    for (uint32_t hp = 0; hp < np; ++hp) {
      if (h_pages_.find(hp) == h_pages_.end()) missing.push_back(hp);
    }
    if (missing.empty()) return rocksdb::Status::OK();
    if (missing.size() == 1) {
      HPageEntry *unused = nullptr;
      return EnsureHPageLoaded(missing[0], &unused);
    }
    std::vector<std::string> keys(missing.size());
    for (size_t i = 0; i < missing.size(); ++i) {
      keys[i] = sg_detail::MakeSubKey32('H', missing[i]);
    }
    std::vector<std::string> vals;
    std::vector<rocksdb::Status> sts;
    kv_->MultiGet(keys, &vals, &sts);
    for (size_t i = 0; i < missing.size(); ++i) {
      const uint32_t hp = missing[i];
      const uint32_t base = hp * kCountsPerHPage;
      const uint32_t n = std::min<uint32_t>(kCountsPerHPage, params_.k - base);
      HPageEntry entry;
      entry.cnts.assign(n, 0U);
      if (sts[i].ok()) {
        if (vals[i].size() > n * 4 || (vals[i].size() % 4) != 0) {
          return rocksdb::Status::Corruption("invalid SG-TopK 'H' page size in MultiGet");
        }
        const auto *ptr = reinterpret_cast<const uint8_t *>(vals[i].data());
        const size_t cnt = vals[i].size() / 4;
        for (size_t j = 0; j < cnt; ++j) entry.cnts[j] = sg_detail::GetBE32(ptr + j * 4);
      } else if (!sts[i].IsNotFound()) {
        return sts[i];
      }
      h_pages_.emplace(hp, std::move(entry));
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status EnsureBPageLoaded(uint32_t bp, BPageEntry **out) {
    auto it = b_pages_.find(bp);
    if (it != b_pages_.end()) {
      *out = &it->second;
      return rocksdb::Status::OK();
    }
    const uint32_t bpp = BucketsPerBPage();
    const uint32_t base = bp * bpp;
    const uint32_t nb = std::min<uint32_t>(bpp, params_.num_buckets - base);
    const size_t expected_bytes = static_cast<size_t>(nb) * SGParams::kColdBucketBytes;
    BPageEntry entry;
    std::string raw;
    auto s = kv_->Get(sg_detail::MakeSubKey32('B', bp), &raw);
    if (s.ok()) {
      if (raw.size() != expected_bytes) {
        return rocksdb::Status::Corruption("invalid SG-TopK 'B' page size");
      }
      entry.raw = std::move(raw);
      entry.exists = true;
    } else if (s.IsNotFound()) {
      entry.raw.assign(expected_bytes, '\0');
      entry.exists = false;
    } else {
      return s;
    }
    auto [ins, _] = b_pages_.emplace(bp, std::move(entry));
    *out = &ins->second;
    return rocksdb::Status::OK();
  }

  rocksdb::Status ReadV(uint32_t slot, std::string *out) {
    auto it = v_cache_.find(slot);
    if (it != v_cache_.end()) {
      *out = it->second.val;
      return rocksdb::Status::OK();
    }
    std::string val;
    auto s = kv_->Get(sg_detail::MakeSubKey32('V', slot), &val);
    if (s.IsNotFound()) return rocksdb::Status::Corruption("missing SG-TopK 'V' record");
    if (!s.ok()) return s;
    *out = val;
    v_cache_.emplace(slot, VEntry{std::move(val), false});
    return rocksdb::Status::OK();
  }

  void WriteV(uint32_t slot, std::string_view item) {
    auto it = v_cache_.find(slot);
    if (it == v_cache_.end()) {
      v_cache_.emplace(slot, VEntry{std::string(item), true});
    } else if (it->second.val != item) {
      it->second.val.assign(item);
      it->second.dirty = true;
    }
  }

  rocksdb::Status ReadColdCount(uint64_t fp64, uint32_t *out) {
    const uint32_t b_idx = static_cast<uint32_t>(fp64 % params_.num_buckets);
    const uint32_t bpp = BucketsPerBPage();
    const uint32_t bp = b_idx / bpp;
    const uint32_t boff = (b_idx % bpp) * SGParams::kColdBucketBytes;
    BPageEntry *page = nullptr;
    auto s = EnsureBPageLoaded(bp, &page);
    if (!s.ok()) return s;

    sg_detail::ColdBucket32B b;
    b.Decode(reinterpret_cast<const uint8_t *>(page->raw.data()) + boff);
    const uint16_t fp16 = sg_detail::DeriveColdFp16(fp64);
    for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
      if (b.fp[i] == fp16) {
        *out = b.cnt[i];
        return rocksdb::Status::OK();
      }
    }
    *out = 0;
    return rocksdb::Status::OK();
  }

  rocksdb::Status RecomputeMin() {
    auto s = EnsureAllHPagesLoaded();
    if (!s.ok()) return s;
    uint32_t ms = 0;
    uint32_t mc = 0xFFFFFFFFU;
    const uint32_t limit = std::min<uint32_t>(params_.k, static_cast<uint32_t>(dir_.fps.size()));
    for (uint32_t i = 0; i < limit; ++i) {
      if (dir_.fps[i] != 0) {
        uint32_t c = h_pages_[i / kCountsPerHPage].cnts[i % kCountsPerHPage];
        if (c < mc) {
          mc = c;
          ms = i;
        }
      }
    }
    dir_.min_slot = ms;
    dir_.min_count = (mc == 0xFFFFFFFFU) ? 0U : mc;
    return rocksdb::Status::OK();
  }

  static void PlaceInColdBucket(sg_detail::ColdBucket32B *b, uint16_t fp16, uint32_t val) {
    if (val <= 65535U) {
      for (size_t i = 0; i < 7; ++i) {
        if (b->fp[i] == fp16 || b->fp[i] == 0) {
          b->fp[i] = fp16;
          b->cnt[i] = val;
          return;
        }
      }
      size_t min_i = 0;
      for (size_t i = 1; i < 7; ++i) {
        if (b->cnt[i] < b->cnt[min_i]) min_i = i;
      }
      if (val > b->cnt[min_i]) {
        b->fp[min_i] = fp16;
        b->cnt[min_i] = val;
      }
    } else {
      for (size_t i = 5; i < 7; ++i) {
        if (b->fp[i] == fp16 || b->fp[i] == 0) {
          b->fp[i] = fp16;
          b->cnt[i] = val;
          return;
        }
      }
      size_t hm = (b->cnt[5] <= b->cnt[6]) ? 5 : 6;
      if (val > b->cnt[hm]) {
        if (b->cnt[hm] <= 65535U) {
          size_t min_lo = 0;
          for (size_t i = 1; i < 5; ++i) {
            if (b->cnt[i] < b->cnt[min_lo]) min_lo = i;
          }
          if (b->fp[min_lo] == 0 || b->cnt[hm] > b->cnt[min_lo]) {
            b->fp[min_lo] = b->fp[hm];
            b->cnt[min_lo] = b->cnt[hm];
          }
        }
        b->fp[hm] = fp16;
        b->cnt[hm] = val;
      }
    }
  }

  rocksdb::Status DemoteToCold(uint64_t ev_fp64, uint32_t ev_cnt) {
    const uint32_t b_idx = static_cast<uint32_t>(ev_fp64 % params_.num_buckets);
    const uint32_t bpp = BucketsPerBPage();
    const uint32_t bp = b_idx / bpp;
    const uint32_t boff = (b_idx % bpp) * SGParams::kColdBucketBytes;
    BPageEntry *page = nullptr;
    auto s = EnsureBPageLoaded(bp, &page);
    if (!s.ok()) return s;

    sg_detail::ColdBucket32B b;
    const auto *orig = reinterpret_cast<const uint8_t *>(page->raw.data()) + boff;
    b.Decode(orig);
    PlaceInColdBucket(&b, sg_detail::DeriveColdFp16(ev_fp64), ev_cnt);
    uint8_t enc[SGParams::kColdBucketBytes];
    b.Encode(enc);
    if (std::memcmp(orig, enc, SGParams::kColdBucketBytes) != 0) {
      std::memcpy(page->raw.data() + boff, enc, SGParams::kColdBucketBytes);
      page->dirty = true;
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status UpdateItem(std::string_view item, uint32_t inc, std::optional<std::string> *expelled) {
    const uint64_t fp64 = sg_detail::SipHash24(item.data(), item.size(), params_.hash_seed);

    int h_slot = -1;
    int empty_slot = -1;
    const uint32_t cur_span = static_cast<uint32_t>(dir_.fps.size());
    for (uint32_t i = 0; i < cur_span; ++i) {
      if (dir_.fps[i] == 0) {
        if (empty_slot < 0) empty_slot = static_cast<int>(i);
        continue;
      }
      if (dir_.fps[i] == fp64) {
        h_slot = static_cast<int>(i);
        break;
      }
    }
    if (empty_slot < 0 && cur_span < params_.k) {
      empty_slot = static_cast<int>(cur_span);
    }

    // 1. Hot-Heap Short-Circuit (bypasses 'B' completely)
    if (h_slot >= 0) {
      const uint32_t hp_id = static_cast<uint32_t>(h_slot) / kCountsPerHPage;
      const uint32_t off = static_cast<uint32_t>(h_slot) % kCountsPerHPage;
      HPageEntry *hp = nullptr;
      auto s = EnsureHPageLoaded(hp_id, &hp);
      if (!s.ok()) return s;
      const uint64_t next = static_cast<uint64_t>(hp->cnts[off]) + inc;
      const uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(next, 0xFFFFFFFFULL));
      if (hp->cnts[off] != clamped) {
        hp->cnts[off] = clamped;
        hp->dirty = true;
      }
      if (dir_.occupied == params_.k && static_cast<uint32_t>(h_slot) == dir_.min_slot) {
        s = RecomputeMin();
        if (!s.ok()) return s;
        dir_.dirty = true;
      }
      return rocksdb::Status::OK();
    }

    // 2. Cold-Start Direct Admission (when occupied < k, insert directly into Hot Heap with zero 'B' I/O)
    if (dir_.occupied < params_.k) {
      const uint32_t s_idx = static_cast<uint32_t>(empty_slot);
      if (s_idx >= dir_.fps.size()) dir_.fps.resize(s_idx + 1, 0ULL);
      dir_.fps[s_idx] = fp64;
      dir_.occupied += 1;
      HPageEntry *hp = nullptr;
      auto s = EnsureHPageLoaded(s_idx / kCountsPerHPage, &hp);
      if (!s.ok()) return s;
      hp->cnts[s_idx % kCountsPerHPage] = inc;
      hp->dirty = true;
      WriteV(s_idx, item);
      if (dir_.occupied == params_.k) {
        s = RecomputeMin();
        if (!s.ok()) return s;
      }
      dir_.dirty = true;
      return rocksdb::Status::OK();
    }

    // 3. Cold 7-Slot 32B Bucket Update + Probabilistic Read-Only Reject
    const uint32_t b_idx = static_cast<uint32_t>(fp64 % params_.num_buckets);
    const uint32_t bpp = BucketsPerBPage();
    const uint32_t bp = b_idx / bpp;
    const uint32_t boff = (b_idx % bpp) * SGParams::kColdBucketBytes;
    BPageEntry *page = nullptr;
    auto s = EnsureBPageLoaded(bp, &page);
    if (!s.ok()) return s;

    sg_detail::ColdBucket32B b;
    const auto *orig = reinterpret_cast<const uint8_t *>(page->raw.data()) + boff;
    b.Decode(orig);

    const uint16_t fp16 = sg_detail::DeriveColdFp16(fp64);
    int hit = -1;
    uint32_t est = 0;

    for (size_t i = 0; i < 7; ++i) {
      if (b.fp[i] == fp16) {
        const uint64_t next = static_cast<uint64_t>(b.cnt[i]) + inc;
        est = static_cast<uint32_t>(std::min<uint64_t>(next, 0xFFFFFFFFULL));
        if (i < 5 && est > 65535U) {
          size_t hm = (b.fp[5] == 0) ? 5 : ((b.fp[6] == 0) ? 6 : ((b.cnt[5] <= b.cnt[6]) ? 5 : 6));
          if (b.fp[hm] == 0) {
            b.fp[hm] = fp16; b.cnt[hm] = est; b.fp[i] = 0; b.cnt[i] = 0; hit = static_cast<int>(hm);
          } else if (b.cnt[hm] <= 65535U) {
            uint16_t tfp = b.fp[hm]; uint32_t tc = b.cnt[hm];
            b.fp[hm] = fp16; b.cnt[hm] = est; b.fp[i] = tfp; b.cnt[i] = tc; hit = static_cast<int>(hm);
          } else if (est > b.cnt[hm]) {
            b.fp[hm] = fp16; b.cnt[hm] = est; b.fp[i] = 0; b.cnt[i] = 0; hit = static_cast<int>(hm);
          } else {
            b.cnt[i] = 65535U; hit = static_cast<int>(i);
          }
        } else {
          b.cnt[i] = est;
          hit = static_cast<int>(i);
        }
        break;
      }
    }

    if (hit < 0) {
      const size_t start_slot = (inc > 65535U) ? 5 : 0;
      for (size_t i = start_slot; i < 7; ++i) {
        if (b.fp[i] == 0) {
          b.fp[i] = fp16;
          b.cnt[i] = inc;
          est = inc;
          hit = static_cast<int>(i);
          break;
        }
      }
    }

    if (hit < 0) {
      size_t min_i = 0;
      for (size_t i = 1; i < 7; ++i) {
        if (b.cnt[i] < b.cnt[min_i]) min_i = i;
      }
      for (uint32_t rem = inc; rem > 0; --rem) {
        if (NextRandUnit() < DecayProb(b.cnt[min_i])) {
          b.cnt[min_i] -= 1;
          if (b.cnt[min_i] == 0) {
            est = rem;
            if (min_i < 5 && rem > 65535U) {
              b.fp[min_i] = 0;
              PlaceInColdBucket(&b, fp16, rem);
              for (size_t idx = 0; idx < 7; ++idx) {
                if (b.fp[idx] == fp16) hit = static_cast<int>(idx);
              }
            } else {
              b.fp[min_i] = fp16;
              b.cnt[min_i] = rem;
              hit = static_cast<int>(min_i);
            }
            break;
          }
        }
      }
    }

    // 4. Guarded Swap into Hot Heap when est > min_count
    const bool promote = (hit >= 0) && (est > dir_.min_count);
    if (promote) {
      b.fp[hit] = 0;
      b.cnt[hit] = 0;
      const uint64_t ev_fp64 = dir_.fps[dir_.min_slot];
      const uint32_t ev_cnt = dir_.min_count;
      if ((ev_fp64 % params_.num_buckets) == b_idx) {
        PlaceInColdBucket(&b, sg_detail::DeriveColdFp16(ev_fp64), ev_cnt);
      }
    }

    uint8_t enc[SGParams::kColdBucketBytes];
    b.Encode(enc);
    if (std::memcmp(orig, enc, SGParams::kColdBucketBytes) != 0) {
      std::memcpy(page->raw.data() + boff, enc, SGParams::kColdBucketBytes);
      page->dirty = true;
    }

    if (promote) {
      const uint32_t victim = dir_.min_slot;
      const uint64_t ev_fp64 = dir_.fps[victim];
      const uint32_t ev_cnt = dir_.min_count;
      if (expelled != nullptr) {
        std::string ev_item;
        s = ReadV(victim, &ev_item);
        if (!s.ok()) return s;
        *expelled = std::move(ev_item);
      }
      if ((ev_fp64 % params_.num_buckets) != b_idx) {
        s = DemoteToCold(ev_fp64, ev_cnt);
        if (!s.ok()) return s;
      }
      dir_.fps[victim] = fp64;
      HPageEntry *hp = nullptr;
      s = EnsureHPageLoaded(victim / kCountsPerHPage, &hp);
      if (!s.ok()) return s;
      hp->cnts[victim % kCountsPerHPage] = est;
      hp->dirty = true;
      WriteV(victim, item);
      s = RecomputeMin();
      if (!s.ok()) return s;
      dir_.dirty = true;
    }

    return rocksdb::Status::OK();
  }

  KV *kv_;
  SGParams params_;
  Rng *rng_;
  const SGDecayTable *decay_table_;
  DirData dir_;
  std::unordered_map<uint32_t, HPageEntry> h_pages_;
  std::unordered_map<uint32_t, BPageEntry> b_pages_;
  std::unordered_map<uint32_t, VEntry> v_cache_;
};

}  // namespace topk_sim
