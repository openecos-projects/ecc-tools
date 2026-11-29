// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>

namespace eccdb {

enum class DomainPackKind : uint16_t
{
  kTiming = 1,
  kParasitic = 2,
  kPower = 3,
  kSignoff = 4,
  kClockTree = 5
};

class DomainPack
{
 public:
  virtual ~DomainPack() = default;

  [[nodiscard]] virtual DomainPackKind kind() const noexcept = 0;
  [[nodiscard]] uint64_t epoch() const noexcept { return _epoch; }

  // Call after editing pack records to invalidate consumers' cached views.
  void markChanged() noexcept { ++_epoch; }
  void clear() noexcept
  {
    clearRecords();
    markChanged();
  }

 protected:
  virtual void clearRecords() noexcept = 0;

 private:
  uint64_t _epoch = 0;
};

}  // namespace eccdb
