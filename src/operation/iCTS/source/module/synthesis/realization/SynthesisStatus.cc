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
/**
 * @file SynthesisStatus.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-29
 * @brief Typed CTS clock-tree synthesis status recording implementation.
 */

#include "synthesis/realization/SynthesisStatus.hh"

#include <string>
#include <vector>

#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "summary/StageSummary.hh"

namespace icts {
namespace {

auto sinkDomainLabel(SinkDomainKind sink_domain) -> const char*
{
  if (sink_domain == SinkDomainKind::kUnknown) {
    return "none";
  }
  return ToString(sink_domain);
}

}  // namespace

auto ToString(SynthesisStatus::State status) -> const char*
{
  switch (status) {
    case SynthesisStatus::kSkipped:
      return "skipped";
    case SynthesisStatus::kFailed:
      return "failed";
    case SynthesisStatus::kFinished:
      return "finished";
  }
  return "failed";
}

auto SynthesisStatus::append(const Clock& clock, State status, SinkDomainKind sink_domain, std::size_t valid_sinks, std::size_t sink_domain_sinks,
                             const std::string& detail) -> void
{
  _records->push_back(ClockSynthStatus{
      .clock_name = clock.get_clock_name(),
      .clock_net_name = clock.get_clock_net_name(),
      .status = ToString(status),
      .sink_domain = sinkDomainLabel(sink_domain),
      .valid_sink_count = valid_sinks,
      .sink_domain_sink_count = sink_domain_sinks,
      .detail = detail,
  });
}

auto SynthesisStatus::appendNoDomain(const Clock& clock, State status, std::size_t valid_sinks, std::size_t sink_domain_sinks, const std::string& detail)
    -> void
{
  append(clock, status, SinkDomainKind::kUnknown, valid_sinks, sink_domain_sinks, detail);
}

}  // namespace icts
