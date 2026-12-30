// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <vector>

#include "session/DomainPack.h"

namespace eccdb {

// Owned serialized payload for domains whose record types are defined by the
// consuming tools. The archive preserves these bytes verbatim.
template <DomainPackKind Kind>
class OpaqueDomainPack final : public DomainPack
{
  static_assert(Kind == DomainPackKind::kTiming || Kind == DomainPackKind::kParasitic || Kind == DomainPackKind::kPower);

 public:
  static constexpr auto kKind = Kind;
  [[nodiscard]] DomainPackKind kind() const noexcept override { return kKind; }
  std::vector<char> payload;

 private:
  void clearRecords() noexcept override { payload.clear(); }
};

using TimingPack = OpaqueDomainPack<DomainPackKind::kTiming>;
using ParasiticPack = OpaqueDomainPack<DomainPackKind::kParasitic>;
using PowerPack = OpaqueDomainPack<DomainPackKind::kPower>;

}  // namespace eccdb
