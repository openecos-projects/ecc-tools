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

#include <queue>

#include "ConnectType.hpp"
#include "Logger.hpp"
#include "Net.hpp"
#include "RTHeader.hpp"
#include "Utility.hpp"

namespace irt {

inline constexpr int32_t kDetourTopNum = 10;
inline constexpr double kDetourMinSteinerLengthUm = 5.0;

struct NetDetourStat
{
  std::string net_name;
  double routed_length = 0;
  double steiner_length = 0;
  double detour_ratio = 0;
};

struct NetDetourSummary
{
  std::vector<NetDetourStat> top_detour_net_list;
  int32_t valid_net_num = 0;
  double avg_detour_ratio = 0;
};

class DetourStat
{
 public:
  static void report(const std::map<int32_t, double>& routed_length_map, const std::map<int32_t, double>& steiner_length_map,
                     std::vector<Net>& net_list, const std::string& stage)
  {
    reportLengths(routed_length_map, steiner_length_map, net_list, stage);
  }

  template <typename RoutedLengths>
  static void reportLengths(const RoutedLengths& routed, const std::map<int32_t, double>& steiner, std::vector<Net>& nets, const std::string& stage)
  {
    auto [clock, signal] = summarize(routed, steiner, nets);
    printSummary(clock, RTUTIL.getString(stage, " clock"));
    printSummary(signal, RTUTIL.getString(stage, " signal"));
  }

  // Supply routed lengths in ascending net-index order for the merge with Steiner lengths.
  template <typename RoutedLengths>
  static std::pair<NetDetourSummary, NetDetourSummary> summarize(const RoutedLengths& routed, const std::map<int32_t, double>& steiner,
                                                               std::vector<Net>& nets)
  {
    const auto visit = [&](auto accept) {
      auto length = steiner.begin();
      for (const auto& [net, wire] : routed) {
        while (length != steiner.end() && length->first < net) {
          ++length;
        }
        if (length == steiner.end()) {
          break;
        }
        if (length->first != net || length->second <= 0) {
          continue;
        }
        const bool clock = hasNet(nets, net) && nets[net].get_connect_type() == ConnectType::kClock;
        if (clock || length->second >= kDetourMinSteinerLengthUm) {
          accept(clock, Entry{net, wire, length->second, wire / length->second});
        }
      }
    };
    Ranking ranking[2];
    visit([&](bool clock, const Entry& entry) { ranking[clock].push(entry); });
    std::vector<Entry> ordered[2];
    const bool signal_ties = ranking[0].hasVisibleTies();
    const bool clock_ties = ranking[1].hasVisibleTies();
    if (signal_ties || clock_ties) {
      // Sort the full input when visible ties occur because their order depends on entries below the cutoff.
      visit([&](bool clock, const Entry& entry) {
        if (clock ? clock_ties : signal_ties) {
          ordered[clock].push_back(entry);
        }
      });
    }
    return {ranking[1].finish(nets, ordered[1]), ranking[0].finish(nets, ordered[0])};
  }

 private:
  struct Entry
  {
    int32_t net;
    double routed;
    double steiner;
    double ratio;
  };

  struct Better
  {
    bool operator()(const Entry& lhs, const Entry& rhs) const
    {
      if (lhs.ratio != rhs.ratio) {
        return lhs.ratio > rhs.ratio;
      }
      return lhs.routed > rhs.routed;
    }
  };

  static bool hasNet(const std::vector<Net>& nets, int32_t net) { return net >= 0 && static_cast<size_t>(net) < nets.size(); }

  struct Ranking
  {
    void push(const Entry& entry)
    {
      ++count;
      total_ratio += entry.ratio;
      // The extra entry detects ties that straddle tenth place.
      if (best.size() < kDetourTopNum + 1) {
        best.push(entry);
      } else if (Better{}(entry, best.top())) {
        best.pop();
        best.push(entry);
      }
    }

    bool hasVisibleTies() const
    {
      auto sorted = best;
      if (sorted.size() <= 1) {
        return false;
      }
      auto previous = sorted.top();
      sorted.pop();
      while (!sorted.empty()) {
        const auto current = sorted.top();
        if (!Better{}(current, previous)) {
          return true;
        }
        previous = current;
        sorted.pop();
      }
      return false;
    }

    NetDetourSummary finish(std::vector<Net>& nets, std::vector<Entry>& ordered)
    {
      if (ordered.empty()) {
        while (!best.empty()) {
          ordered.push_back(best.top());
          best.pop();
        }
        std::ranges::reverse(ordered);
      } else {
        std::ranges::sort(ordered, Better{});
      }
      NetDetourSummary summary;
      summary.valid_net_num = count;
      if (count > 0) {
        summary.avg_detour_ratio = total_ratio / count;
      }
      const size_t top_count = std::min<size_t>(kDetourTopNum, ordered.size());
      for (size_t i = 0; i < top_count; ++i) {
        const auto& entry = ordered[i];
        summary.top_detour_net_list.push_back(
            {hasNet(nets, entry.net) ? nets[entry.net].get_net_name() : std::string{}, entry.routed, entry.steiner, entry.ratio});
      }
      return summary;
    }

    std::priority_queue<Entry, std::vector<Entry>, Better> best;
    int32_t count = 0;
    double total_ratio = 0;
  };

  static void printSummary(const NetDetourSummary& summary, const std::string& stage)
  {
    RTLOG.info(Loc::current(), stage, " detour: valid_net=", summary.valid_net_num, ", avg_ratio=",
               RTUTIL.formatByTwoDecimalPlaces(summary.avg_detour_ratio));
    fort::char_table detour_table;
    detour_table.set_cell_text_align(fort::text_align::right);
    detour_table << fort::header << "net"
                 << "routed(um)"
                 << "steiner(um)"
                 << "ratio" << fort::endr;
    for (const NetDetourStat& stat : summary.top_detour_net_list) {
      detour_table << stat.net_name << RTUTIL.formatByTwoDecimalPlaces(stat.routed_length)
                   << RTUTIL.formatByTwoDecimalPlaces(stat.steiner_length) << RTUTIL.formatByTwoDecimalPlaces(stat.detour_ratio) << fort::endr;
    }
    RTUTIL.printTableList({detour_table});
  }
};

}  // namespace irt
