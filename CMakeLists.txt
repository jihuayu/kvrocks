cmake_minimum_required(VERSION 3.16)
project(topk_simulator_mvp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(TOPK_SIM_USE_ROCKSDB "Use real RocksDB public headers instead of local stub" OFF)
option(TOPK_SIM_STANDALONE_ROCKSDB "Build standalone embedded RocksDB benchmark against system librocksdb" OFF)

add_executable(topk_sim_mvp main.cc)
target_include_directories(topk_sim_mvp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(topk_sim_mvp PRIVATE -Wall -Wextra -Wpedantic)

add_executable(topk_sim_bench bench_main.cc)
target_include_directories(topk_sim_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(topk_sim_bench PRIVATE -Wall -Wextra -Wpedantic)

add_executable(stage1_test tests/stage1_test.cc)
target_include_directories(stage1_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(stage1_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(stage1_test_debug tests/stage1_test.cc)
target_include_directories(stage1_test_debug PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(stage1_test_debug PRIVATE -Wall -Wextra -Wpedantic -g -O0)
target_compile_definitions(stage1_test_debug PRIVATE TOPK_SIM_DEBUG=1)

add_executable(stage2_cc_test tests/stage2_cc_test.cc)
target_include_directories(stage2_cc_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(stage2_cc_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(stage3_hk_test tests/stage3_hk_test.cc)
target_include_directories(stage3_hk_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(stage3_hk_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(stage4_heap_fixed_test tests/stage4_heap_fixed_test.cc)
target_include_directories(stage4_heap_fixed_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(stage4_heap_fixed_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(stage5_sg_test tests/stage5_sg_test.cc)
target_include_directories(stage5_sg_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(stage5_sg_test PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME stage1_test COMMAND stage1_test)
add_test(NAME stage2_cc_test COMMAND stage2_cc_test)
add_test(NAME stage3_hk_test COMMAND stage3_hk_test)
add_test(NAME stage4_heap_fixed_test COMMAND stage4_heap_fixed_test)
add_test(NAME stage5_sg_test COMMAND stage5_sg_test)

if(TOPK_SIM_USE_ROCKSDB)
  target_compile_definitions(topk_sim_mvp PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(topk_sim_bench PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(stage1_test PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(stage1_test_debug PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(stage2_cc_test PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(stage3_hk_test PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(stage4_heap_fixed_test PRIVATE TOPK_SIM_USE_ROCKSDB=1)
  target_compile_definitions(stage5_sg_test PRIVATE TOPK_SIM_USE_ROCKSDB=1)
endif()

if(TOPK_SIM_STANDALONE_ROCKSDB)
  add_executable(sg_bench_rocksdb sg_bench_rocksdb.cc)
  target_include_directories(sg_bench_rocksdb PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(sg_bench_rocksdb PRIVATE -Wall -Wextra -Wpedantic)
  target_compile_definitions(sg_bench_rocksdb PRIVATE TOPK_SIM_USE_ROCKSDB=1 TOPK_SIM_STANDALONE_ROCKSDB=1)
  target_link_libraries(sg_bench_rocksdb PRIVATE rocksdb snappy lz4 zstd z bz2 pthread)
endif()
