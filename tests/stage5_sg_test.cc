/**
 * @file stage5_sg_test.cc
 * @brief Unit tests for SG-TopK metadata, 32 B 7-slot cold bucket, QUERY/LIST/ADD invariants, and zero-write rejection.
 */
#include <cassert>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "common/kv_adapter.h"
#include "common/trace_runner.h"
#include "sg/sg_topk.h"

namespace {

using namespace topk_sim;

void Check(bool cond, const char *msg) {
  if (!cond) {
    std::cerr << "FAILED: " << msg << "\n";
    std::exit(1);
  }
}

void TestMetadataAndSipHash() {
  SGMetadata m1;
  m1.version = 987654321ULL;
  m1.params = SGParams::FromReserve(50, 2000, 7, 0.925, 0xCAFEBABE12345678ULL);
  Check(m1.params.IsValid(), "SGParams FromReserve must be valid");
  // 2000 * 7 * 8 = 112,000 B => ceil(112000 / 32) = 3,500 buckets (zero bit_floor truncation loss!)
  Check(m1.params.num_buckets == 3500U, "FromReserve must preserve full 112,000 B capacity without bit_floor loss");

  std::string raw;
  m1.Encode(&raw);
  Check(raw.size() == SGMetadata::kEncodedSize, "SGMetadata encoded size mismatch");

  SGMetadata m2;
  Check(m2.Decode(raw).ok(), "SGMetadata decode failed");
  Check(m2.version == m1.version && m2.params.k == 50 && m2.params.num_buckets == 3500U &&
            m2.params.hash_seed == 0xCAFEBABE12345678ULL,
        "SGMetadata round-trip mismatch");

  uint64_t h_a = sg_detail::SipHash24("hotkey_1", 8, m1.params.hash_seed);
  uint64_t h_b = sg_detail::SipHash24("hotkey_1", 8, m1.params.hash_seed ^ 1ULL);
  Check(h_a != 0 && h_b != 0 && h_a != h_b, "SipHash24 must be non-zero and seed-dependent");
}

void TestQueryListAddExactConsistency() {
  // Verify k=3 TopK never reports >3 items in QUERY and matches LIST & ADD expelled replies 1:1
  KvrocksKV kv("sg_k3_invariant", 1);
  SGParams p = SGParams::FromReserve(3, 64, 7, 0.9, 42ULL);
  SGDecayTable lut(p.decay);
  Rng rng(42);

  auto exec = [&](const TopKCommand &cmd, CommandReply *rep) {
    SGTopK<KvrocksKV> sg(&kv, p, &rng, &lut);
    Check(sg.ExecuteCommand(cmd, rep).ok(), "ExecuteCommand failed");
  };

  exec(TopKCommand{CommandType::kReserve, {}, {}}, nullptr);
  CommandReply r1;
  exec(TopKCommand{CommandType::kIncrBy, {"a", "b", "c"}, {100, 50, 20}}, &r1);
  Check(r1.expelled.size() == 3 && !r1.expelled[0] && !r1.expelled[1] && !r1.expelled[2],
        "first 3 items in k=3 must not expel");

  // Sparse cold-start check: with 3 items in k=3, zero 'B' pages should exist!
  for (const auto &[sk, _] : kv.snapshot()) {
    Check(sk[0] != 'B', "cold-start with occupied <= k must not allocate 'B' pages");
  }

  // Insert "d" with count 35 -> must expel "c" (20) and demote "c"(20) to 'B'!
  CommandReply r2;
  exec(TopKCommand{CommandType::kIncrBy, {"d"}, {35}}, &r2);
  Check(r2.expelled.size() == 1 && r2.expelled[0].has_value() && *r2.expelled[0] == "c",
        "4th item exceeding min_count must expel exact min item 'c'");

  // QUERY across {"a", "b", "c", "d"} must match LIST {"a", "b", "d"} 1:1
  CommandReply rq, rl, rc;
  exec(TopKCommand{CommandType::kQuery, {"a", "b", "c", "d"}, {}}, &rq);
  exec(TopKCommand{CommandType::kList, {}, {}}, &rl);
  exec(TopKCommand{CommandType::kCount, {"a", "b", "c", "d"}, {}}, &rc);

  Check(rq.query_results == (std::vector<bool>{true, true, false, true}), "QUERY mismatch on k=3");
  Check(rl.list_results.size() == 3 && rl.list_results[0].first == "a" &&
            rl.list_results[1].first == "b" && rl.list_results[2].first == "d",
        "LIST order mismatch on k=3");
  // Demoted 'c' must retain its historical count (20) in 'B'!
  Check(rc.count_results == (std::vector<uint32_t>{100, 50, 20, 35}),
        "Demoted item 'c' must retain count=20 in cold bucket");
}

void Test32BitHighCounterPromotionAndZeroWriteMouseReject() {
  KvrocksKV kv("sg_hi_reject", 1);
  SGParams p = SGParams::FromExactBudget(2, 512, 0.9, 12345ULL); // 16 buckets
  SGDecayTable lut(p.decay);
  Rng rng(99);

  auto exec = [&](const TopKCommand &cmd, CommandReply *rep = nullptr) {
    SGTopK<KvrocksKV> sg(&kv, p, &rng, &lut);
    Check(sg.ExecuteCommand(cmd, rep).ok(), "ExecuteCommand failed");
  };

  exec(TopKCommand{CommandType::kReserve, {}, {}});
  // Seed Top-2 with huge counts (> 65,535): 200,000 and 150,000
  exec(TopKCommand{CommandType::kIncrBy, {"king_1", "king_2"}, {200000, 150000}});

  // Climb a challenger in cold bucket past 65,535 (50,000 + 60,000 + 50,000 = 160,000 > 150,000)
  exec(TopKCommand{CommandType::kIncrBy, {"challenger"}, {50000}});
  exec(TopKCommand{CommandType::kIncrBy, {"challenger"}, {60000}}); // crosses 65,535 inside 32B cold bucket!
  CommandReply rep;
  exec(TopKCommand{CommandType::kIncrBy, {"challenger"}, {50000}}, &rep); // 160,000 > 150,000 -> expels king_2!
  Check(rep.expelled.size() == 1 && rep.expelled[0].has_value() && *rep.expelled[0] == "king_2",
        "challenger crossing 65,535 in cold bucket must promote and expel king_2");

  // Fill cold buckets with warm counts (100), then feed 1,000 single-hit mouse items and check zero-write rejection!
  for (int i = 0; i < 300; ++i) {
    exec(TopKCommand{CommandType::kIncrBy, {"warm_" + std::to_string(i)}, {100}});
  }
  const uint64_t puts_before = kv.stats().put_count;
  for (int i = 0; i < 1000; ++i) {
    exec(TopKCommand{CommandType::kAdd, {"mouse_noise_" + std::to_string(i)}, {}});
  }
  const uint64_t mouse_puts = kv.stats().put_count - puts_before;
  // With min_cnt ~= 100 and decay=0.9 (0.9^100 = 2.6e-5), >99% of mouse items must emit ZERO Puts!
  Check(mouse_puts < 20, "probabilistic read-only reject must suppress >98% of mouse writes");
}

}  // namespace

int main() {
  TestMetadataAndSipHash();
  TestQueryListAddExactConsistency();
  Test32BitHighCounterPromotionAndZeroWriteMouseReject();
  std::cout << "stage5_sg_test: ALL PASSED\n";
  return 0;
}
