#pragma once

#include <string>
#include <string_view>

#include "sfs/core/Config.hpp"
#include "sfs/core/Status.hpp"
#include "sfs/fdm/FDMConfig.hpp"
#include "sfs/frw/FRWConfig.hpp"

namespace ircx::field_solver {

struct FieldSolverConfig
{
  sfs::AccuracyPreset preset = sfs::AccuracyPreset::Balanced;
  sfs::fdm::FDM2DConfig fdm2d = sfs::fdm::FDM2DConfig::balanced();
  sfs::frw::FRWCompileConfig frw_compile = sfs::frw::FRWCompileConfig::balanced();
  sfs::frw::FRWSolveConfig frw_solve = sfs::frw::FRWSolveConfig::balanced();

  // Optional minimum coupling capacitance filter in fF when writing RCData (0 keeps all > 0)
  double coupling_cap_threshold_ff = 0.0;

  // When false, inherit thread_number from iRCX Config (ecc config); when true, use explicit set_fs -num_threads
  bool has_thread_override = false;
  int thread_override = 1;

  int resolveThreads(int host_thread_number) const noexcept
  {
    if (has_thread_override) {
      if (thread_override > 0) {
        return thread_override;
      }
      return sfs::ExecutionConfig{0}.resolve_threads();
    }
    return host_thread_number > 0 ? host_thread_number : 1;
  }

  sfs::Status applyPreset(std::string_view preset_text) noexcept
  {
    sfs::AccuracyPreset target = sfs::AccuracyPreset::Balanced;
    if (preset_text == "default" || preset_text == "DEFAULT" || preset_text.empty()) {
      target = sfs::AccuracyPreset::Balanced;
    } else {
      if (sfs::Status st = sfs::parse_accuracy_preset(preset_text, target); !st.ok()) {
        return st;
      }
    }
    preset = target;
    fdm2d = sfs::fdm::FDM2DConfig::from_preset(target);
    frw_compile = sfs::frw::FRWCompileConfig::from_preset(target);
    frw_solve = sfs::frw::FRWSolveConfig::from_preset(target);
    if (has_thread_override) {
      fdm2d.exec.num_threads = thread_override;
      frw_compile.exec.num_threads = thread_override;
      frw_solve.exec.num_threads = thread_override;
    }
    return sfs::Status::success();
  }
};

}  // namespace ircx::field_solver
