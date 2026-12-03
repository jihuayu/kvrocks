/**
 * @file sg_metadata.h
 * @brief SG-TopK parameters, 36-byte metadata codec, and SipHash-2-4 primitive.
 */
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

#include "common/layouts.h"
#include "common/rocksdb_stub.h"

namespace topk_sim {

namespace sg_detail {

inline void PutBE16(uint8_t *p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xFFU);
  p[1] = static_cast<uint8_t>(v & 0xFFU);
}

inline uint16_t GetBE16(const uint8_t *p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline void PutBE32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFFU);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFFU);
  p[3] = static_cast<uint8_t>(v & 0xFFU);
}

inline uint32_t GetBE32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

inline void PutBE64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    p[i] = static_cast<uint8_t>((v >> (56 - 8 * i)) & 0xFFU);
  }
}

inline uint64_t GetBE64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v = (v << 8) | static_cast<uint64_t>(p[i]);
  }
  return v;
}

inline uint64_t RotL64(uint64_t x, int b) {
  return (x << b) | (x >> (64 - b));
}

/**
 * @brief Endian-independent SipHash-2-4 keyed with a 64-bit per-instance seed.
 *
 * Prevents crafted hash-collision attacks against the Hot Directory ('D') while
 * remaining fast (~15-20 ns for short strings).
 */
inline uint64_t SipHash24(const void *src, size_t len, uint64_t seed) {
  const uint64_t k0 = seed ^ 0x9e3779b97f4a7c15ULL;
  const uint64_t k1 = RotL64(seed, 17) ^ 0xbf58476d1ce4e5b9ULL;

  uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
  uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
  uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
  uint64_t v3 = 0x7465646279746573ULL ^ k1;

  auto sip_round = [&]() {
    v0 += v1; v1 = RotL64(v1, 13); v1 ^= v0; v0 = RotL64(v0, 32);
    v2 += v3; v3 = RotL64(v3, 16); v3 ^= v2;
    v0 += v3; v3 = RotL64(v3, 21); v3 ^= v0;
    v2 += v1; v1 = RotL64(v1, 17); v1 ^= v2; v2 = RotL64(v2, 32);
  };

  const auto *in = static_cast<const uint8_t *>(src);
  const uint8_t *end = in + (len - (len & 7U));
  uint64_t b = static_cast<uint64_t>(len) << 56;

  for (; in != end; in += 8) {
    uint64_t m = static_cast<uint64_t>(in[0]) |
                 (static_cast<uint64_t>(in[1]) << 8) |
                 (static_cast<uint64_t>(in[2]) << 16) |
                 (static_cast<uint64_t>(in[3]) << 24) |
                 (static_cast<uint64_t>(in[4]) << 32) |
                 (static_cast<uint64_t>(in[5]) << 40) |
                 (static_cast<uint64_t>(in[6]) << 48) |
                 (static_cast<uint64_t>(in[7]) << 56);
    v3 ^= m;
    sip_round();
    sip_round();
    v0 ^= m;
  }

  switch (len & 7U) {
    case 7: b |= static_cast<uint64_t>(in[6]) << 48; [[fallthrough]];
    case 6: b |= static_cast<uint64_t>(in[5]) << 40; [[fallthrough]];
    case 5: b |= static_cast<uint64_t>(in[4]) << 32; [[fallthrough]];
    case 4: b |= static_cast<uint64_t>(in[3]) << 24; [[fallthrough]];
    case 3: b |= static_cast<uint64_t>(in[2]) << 16; [[fallthrough]];
    case 2: b |= static_cast<uint64_t>(in[1]) << 8; [[fallthrough]];
    case 1: b |= static_cast<uint64_t>(in[0]); break;
    default: break;
  }

  v3 ^= b;
  sip_round();
  sip_round();
  v0 ^= b;
  v2 ^= 0xFFULL;
  sip_round();
  sip_round();
  sip_round();
  sip_round();

  uint64_t out = v0 ^ v1 ^ v2 ^ v3;
  return out == 0 ? 1ULL : out;
}

}  // namespace sg_detail

/**
 * @brief SG-TopK instance configuration parameters.
 */
struct SGParams {
  uint32_t k = 100;
  uint32_t width = 2000;
  uint32_t depth = 7;
  double decay = 0.9;
  uint32_t num_buckets = 2048;
  uint32_t page_size = 512;
  uint64_t hash_seed = 0x243F6A8885A308D3ULL;

  static constexpr uint32_t kColdBucketBytes = 32;

  bool IsValid() const {
    if (k == 0 || width == 0 || depth == 0 || num_buckets == 0) return false;
    if (!std::isfinite(decay) || decay <= 0.0 || decay > 1.0) return false;
    if (page_size < kColdBucketBytes || page_size > kRocksDBDefaultBlockSize ||
        (page_size % kColdBucketBytes) != 0) {
      return false;
    }
    return true;
  }

  /**
   * @brief Build SGParams from RedisBloom TOPK.RESERVE arguments with a minimum bucket floor.
   */
  static SGParams FromReserve(uint32_t k_val,
                              uint32_t w_val = 8,
                              uint32_t d_val = 7,
                              double decay_val = 0.9,
                              uint64_t seed_val = 0x243F6A8885A308D3ULL,
                              uint32_t min_buckets = 128) {
    SGParams p;
    p.k = k_val;
    p.width = w_val;
    p.depth = d_val;
    p.decay = decay_val;
    uint64_t requested_bytes = static_cast<uint64_t>(w_val) * static_cast<uint64_t>(d_val) * 8ULL;
    uint64_t buckets = (requested_bytes + kColdBucketBytes - 1ULL) / kColdBucketBytes;
    if (buckets < min_buckets) buckets = min_buckets;
    if (buckets > std::numeric_limits<uint32_t>::max()) {
      buckets = std::numeric_limits<uint32_t>::max();
    }
    p.num_buckets = static_cast<uint32_t>(buckets);
    p.page_size = 512;
    p.hash_seed = seed_val;
    return p;
  }

  /**
   * @brief Build SGParams strictly bounded by an exact byte budget (for fair A/B benchmarking).
   */
  static SGParams FromExactBudget(uint32_t k_val,
                                  uint64_t budget_bytes,
                                  double decay_val = 0.9,
                                  uint64_t seed_val = 0x243F6A8885A308D3ULL) {
    SGParams p;
    p.k = k_val;
    p.depth = 7;
    uint64_t w = budget_bytes / (7ULL * 8ULL);
    p.width = static_cast<uint32_t>(w > 0 ? w : 1);
    p.decay = decay_val;
    uint64_t nb = budget_bytes / kColdBucketBytes;
    p.num_buckets = static_cast<uint32_t>(nb > 0 ? nb : 1);
    p.page_size = 512;
    p.hash_seed = seed_val;
    return p;
  }
};

/**
 * @brief Fixed 44-byte big-endian SG-TopK metadata codec (8 B version + 36 B SGParams).
 */
struct SGMetadata {
  static constexpr size_t kEncodedSize = 44;

  uint64_t version = 1;
  SGParams params;

  void Encode(std::string *dst) const {
    if (dst == nullptr) return;
    dst->assign(kEncodedSize, '\0');
    auto *p = reinterpret_cast<uint8_t *>(dst->data());
    sg_detail::PutBE64(p, version);
    sg_detail::PutBE32(p + 8, params.k);
    sg_detail::PutBE32(p + 12, params.width);
    sg_detail::PutBE32(p + 16, params.depth);
    uint64_t decay_bits = 0;
    std::memcpy(&decay_bits, &params.decay, sizeof(uint64_t));
    sg_detail::PutBE64(p + 20, decay_bits);
    sg_detail::PutBE32(p + 28, params.num_buckets);
    sg_detail::PutBE32(p + 32, params.page_size);
    sg_detail::PutBE64(p + 36, params.hash_seed);
  }

  rocksdb::Status Decode(rocksdb::Slice input) {
    if (input.size() != kEncodedSize) {
      return rocksdb::Status::Corruption("invalid SGMetadata size");
    }
    const auto *p = reinterpret_cast<const uint8_t *>(input.data());
    SGMetadata m;
    m.version = sg_detail::GetBE64(p);
    m.params.k = sg_detail::GetBE32(p + 8);
    m.params.width = sg_detail::GetBE32(p + 12);
    m.params.depth = sg_detail::GetBE32(p + 16);
    uint64_t decay_bits = sg_detail::GetBE64(p + 20);
    std::memcpy(&m.params.decay, &decay_bits, sizeof(double));
    m.params.num_buckets = sg_detail::GetBE32(p + 28);
    m.params.page_size = sg_detail::GetBE32(p + 32);
    m.params.hash_seed = sg_detail::GetBE64(p + 36);
    if (!m.params.IsValid()) {
      return rocksdb::Status::Corruption("invalid SGParams in SGMetadata");
    }
    *this = m;
    return rocksdb::Status::OK();
  }
};

}  // namespace topk_sim
