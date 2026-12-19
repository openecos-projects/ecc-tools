#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "sfs/core/Status.hpp"

namespace sfs {

namespace SolveWarning {
inline constexpr std::uint32_t kNone                   = 0u;
inline constexpr std::uint32_t kMaxItersReached        = 1u << 0;
inline constexpr std::uint32_t kMaxWalksReached        = 1u << 1;
inline constexpr std::uint32_t kWalkHopsTruncated      = 1u << 2;
inline constexpr std::uint32_t kFallbackPreconditioner = 1u << 3;
}  // namespace SolveWarning

enum class CouplingSink : std::uint8_t {
  SignalConductor = 0,
  GroundShield = 1,
  BoundaryGround = 2,
  FarFieldOrHalo = 3
};

struct SolveStats {
  double setup_ms = 0.0;
  double solve_ms = 0.0;
  double total_ms = 0.0;
  std::size_t num_unknowns = 0;
  std::size_t num_walks = 0;
  std::size_t iterations = 0;

  bool converged = true;
  double achieved_error = 0.0;
  double charge_closure_error = 0.0;
  std::size_t truncated_walks = 0;
  std::uint32_t warning_flags = 0;

  constexpr bool has_warning(std::uint32_t flag) const noexcept {
    return (warning_flags & flag) != 0u;
  }
};

struct TagCoupling {
  int src_tag = 0;
  int dst_cond = -1;
  int dst_tag = 0;
  double capacitance = 0.0;
  double std_error = 0.0;
  CouplingSink sink = CouplingSink::SignalConductor;
};

struct SolveResult {
  int master_id = 0;

  std::vector<double> capacitances;

  std::vector<double> std_errors;

  std::vector<TagCoupling> tag_couplings;

  SolveStats stats{};

  double total_self_capacitance() const {
    if (master_id < 0 || static_cast<std::size_t>(master_id) >= capacitances.size()) {
      throw_status_error(Status::error(
          ErrorCode::IndexOutOfRange,
          "sfs::SolveResult::total_self_capacitance(): invalid master_id"));
    }
    return capacitances[static_cast<std::size_t>(master_id)];
  }

  double ground_capacitance() const {
    double sum_row = 0.0;
    for (double c : capacitances) {
      sum_row += c;
    }
    return std::max(0.0, sum_row);
  }

  double coupling_capacitance(int cond_id) const {
    if (cond_id < 0 || static_cast<std::size_t>(cond_id) >= capacitances.size()) {
      throw_status_error(Status::error(
          ErrorCode::IndexOutOfRange,
          "sfs::SolveResult::coupling_capacitance(): cond_id out of range"));
    }
    if (cond_id == master_id) {
      return 0.0;
    }
    return std::max(0.0, -capacitances[static_cast<std::size_t>(cond_id)]);
  }
};

}  // namespace sfs
