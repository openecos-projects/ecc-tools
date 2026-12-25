// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "DelayCache.hpp"

#include <atomic>
#include <cstdint>

namespace ipw {
namespace {
std::atomic<std::uint64_t> cache_generation{0};
}  // namespace

DelayCache& DelayCache::threadCache()
{
  static thread_local DelayCache cache;
  static thread_local std::uint64_t seen_generation = 0;
  const auto generation = cache_generation.load(std::memory_order_acquire);
  if (seen_generation != generation) {
    cache.clear();
    seen_generation = generation;
  }
  return cache;
}

void DelayCache::invalidateAllThreads()
{
  cache_generation.fetch_add(1, std::memory_order_release);
  threadCache();  // Apply the new generation immediately on the calling thread.
}

void DelayCache::clear()
{
  _parasitic_graph_map.clear();
  _parasitic_corner_state_map.clear();
  _parasitic_dmp_model_map.clear();
  _parasitic_dmp_timing_result_map.clear();
  _parasitic_arnoldi_model_map.clear();
  _parasitic_arnoldi_timing_result_map.clear();
  _parasitic_input_port_result_map.clear();
}

}  // namespace ipw
