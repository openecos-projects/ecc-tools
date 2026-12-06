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
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace irt {

struct DRWireViaCost
{
  static constexpr double prefer_wire_unit = 1.0;
  static constexpr double non_prefer_wire_unit = 2.5 * prefer_wire_unit;

  static constexpr double viaUnit(int32_t track_pitch_dbu) { return 2 * non_prefer_wire_unit * track_pitch_dbu; }
};

inline constexpr double acceptanceViaCost(double native_via_cost)
{
  return 2.0 * native_via_cost;
}

// Run slot zero on the coordinator and wait for every reader before editing the shared geometry.
class RoutingSearchWorkers
{
 public:
  explicit RoutingSearchWorkers(size_t size) { ensureSize(size); }

  void ensureSize(size_t size)
  {
    if (!size) {
      throw std::invalid_argument("GR search needs at least one worker");
    }
    if (size <= this->size()) {
      return;
    }
    slots_.reserve(size - 1);
    try {
      for (size_t i = slots_.size() + 1; i < size; ++i) {
        slots_.push_back(std::make_unique<Slot>());
        auto* slot = slots_.back().get();
        slot->thread = std::thread([this, i, slot] {
          while (true) {
            slot->start.acquire();
            if (stop_.load(std::memory_order_relaxed)) {
              return;
            }
            try {
              fn_(ctx_, i);
            } catch (...) {
              slot->error = std::current_exception();
            }
            if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
              remaining_.notify_one();
            }
          }
        });
      }
    } catch (...) {
      stop();
      throw;
    }
  }
  ~RoutingSearchWorkers() { stop(); }
  RoutingSearchWorkers(const RoutingSearchWorkers&) = delete;
  RoutingSearchWorkers& operator=(const RoutingSearchWorkers&) = delete;

  size_t size() const { return slots_.size() + 1; }

  template <class Fn>
  void run(size_t count, Fn&& work)
  {
    if (!count) {
      return;
    }
    if (count > size()) {
      throw std::out_of_range("GR batch exceeds worker count");
    }
    if (count == 1) {
      work(0);
      return;
    }
    auto invoke = [&work](size_t i) { work(i); };
    ctx_ = &invoke;
    fn_ = [](void* ctx, size_t i) { (*static_cast<decltype(invoke)*>(ctx))(i); };
    remaining_.store(count - 1, std::memory_order_release);
    for (size_t i = 1; i < count; ++i) {
      slots_[i - 1]->error = nullptr;
      slots_[i - 1]->start.release();
    }
    std::exception_ptr error;
    try {
      fn_(ctx_, 0);
    } catch (...) {
      error = std::current_exception();
    }
    for (size_t rem = remaining_.load(std::memory_order_acquire); rem != 0; rem = remaining_.load(std::memory_order_acquire)) {
      remaining_.wait(rem, std::memory_order_acquire);
    }
    for (size_t i = 1; i < count; ++i) {
      auto& slot = *slots_[i - 1];
      if (!error) {
        error = slot.error;
      }
    }
    fn_ = nullptr;
    ctx_ = nullptr;
    if (error) {
      std::rethrow_exception(error);
    }
  }

 private:
  struct alignas(64) Slot
  {
    std::binary_semaphore start{0};
    std::exception_ptr error;
    std::thread thread;
  };
  void stop()
  {
    stop_.store(true, std::memory_order_relaxed);
    for (auto& slot : slots_) {
      if (slot->thread.joinable()) {
        slot->start.release();
      }
    }
    for (auto& slot : slots_) {
      if (slot->thread.joinable()) {
        slot->thread.join();
      }
    }
  }
  std::vector<std::unique_ptr<Slot>> slots_;
  void (*fn_)(void*, size_t) = nullptr;
  void* ctx_ = nullptr;
  std::atomic<bool> stop_{false};
  alignas(64) std::atomic<size_t> remaining_{0};
};

}
