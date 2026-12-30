// Nearest-neighbor geometry and duplicate ownership for P-grid queries.
#include "GridNeighborhood.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>

namespace ircx::pattern {
namespace {

std::vector<GridNeighborhood::Piece> applyDuplicateMasks(const std::vector<GridNeighborhood::Piece>& pieces,
                                                         std::vector<std::pair<std::int64_t, std::int64_t>>& masks,
                                                         std::int64_t& duplicate_dbu_out)
{
  std::sort(masks.begin(), masks.end());
  std::vector<std::pair<std::int64_t, std::int64_t>> merged;
  for (const auto& mask : masks) {
    if (!merged.empty() && mask.first <= merged.back().second) {
      merged.back().second = std::max(merged.back().second, mask.second);
    } else {
      merged.push_back(mask);
    }
  }
  for (const auto& mask : merged) {
    duplicate_dbu_out += mask.second - mask.first;
  }

  std::vector<GridNeighborhood::Piece> owned;
  for (const auto& part : pieces) {
    auto cursor = part.lo;
    for (const auto& mask : merged) {
      const auto a = std::max(cursor, mask.first);
      const auto b = std::min(part.hi, mask.second);
      if (a >= b) {
        continue;
      }
      if (cursor < a) {
        auto copy = part;
        copy.lo = cursor;
        copy.hi = a;
        owned.push_back(std::move(copy));
      }
      auto duplicate = part;
      duplicate.lo = a;
      duplicate.hi = b;
      duplicate.duplicate = true;
      owned.push_back(std::move(duplicate));
      cursor = b;
    }
    if (cursor < part.hi) {
      auto copy = part;
      copy.lo = cursor;
      owned.push_back(std::move(copy));
    }
  }
  return owned;
}

}  // namespace

std::size_t GridNeighborhood::owner(const ircx::TopoEdge& e)
{
  return (std::size_t(e.get_is_special_net()) << 32) | std::uint32_t(e.get_net_idx());
}

GridNeighborhood::GridNeighborhood(ircx::TopoPool& pool)
{
  const char* output = std::getenv("IRCX_MULTI_OUTPUT");
  if (output && *output) {
    report_directory_ = output;
  }

  auto add = [&](auto& edge) {
    if (!edge.get_is_wire()) {
      return;
    }
    auto& r = edge.get_shape();
    const bool horiz = edge.get_line_segment().get_is_horizontal();
    const auto a = horiz ? boost::polygon::yl(r) : boost::polygon::xl(r);
    const auto b = horiz ? boost::polygon::yh(r) : boost::polygon::xh(r);
    auto& index = index_[{edge.get_layer_idx(), horiz}];
    index.ids.push_back(entries_.size());
    entry_ids_[&edge] = entries_.size();
    entries_.push_back({&edge, a, b});
  };

  for (auto& e : pool.get_edge_pool()) {
    add(e);
  }
  for (auto& e : pool.get_special_edge_pool()) {
    add(e);
  }

  for (auto& [key, index] : index_) {
    std::sort(index.ids.begin(), index.ids.end(), [&](auto a, auto b) {
      return entries_[a].edge->get_line_segment().get_coord() < entries_[b].edge->get_line_segment().get_coord();
    });
    std::vector<SpatialValue> values;
    values.reserve(index.ids.size());
    for (auto id : index.ids) {
      const auto& entry = entries_[id];
      const auto line = entry.edge->get_capacitance_line();
      values.push_back({Box(Point(line.get_lower(), entry.x0), Point(line.get_upper(), entry.x1)), id});
    }
    index.spatial = SpatialIndex(values.begin(), values.end());
  }
}

void GridNeighborhood::writeStats() const
{
  if (!report_directory_) {
    return;
  }
  std::ofstream out(*report_directory_ / "grid_stats.txt");
  out << "spans " << spans_ << "\ntotal_dbu " << total_dbu_ << "\nduplicate_dbu " << duplicate_dbu_
      << "\noverlap_spans " << overlap_spans_ << "\noverlap_dbu " << overlap_dbu_ << "\ngrid_dbu " << grid_dbu_
      << "\ngrid_width_clamped_dbu " << grid_width_clamped_dbu_ << "\ngrid_gap_clamped_dbu " << grid_gap_clamped_dbu_
      << '\n';
}

void GridNeighborhood::recordGridCoverage(std::int64_t length, bool width_clamped, bool gap_clamped)
{
  grid_dbu_ += length;
  if (width_clamped) {
    grid_width_clamped_dbu_ += length;
  }
  if (gap_clamped) {
    grid_gap_clamped_dbu_ += length;
  }
}

void GridNeighborhood::recordQuery(ircx::TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu)
{
  if (report_directory_) {
    pieces(master, lo, hi, micron_per_dbu, true);
  }
}

void GridNeighborhood::excludeBridges(const Entry& master, std::vector<NearestRun>& runs) const
{
  auto same_net = [&](const NearestRun& run) {
    return !run.ids.empty() && owner(*master.edge) == owner(*entries_[run.ids.front()].edge);
  };
  if (master.edge->get_is_special_net() || std::none_of(runs.begin(), runs.end(), same_net)) {
    return;
  }
  const auto perpendicular = index_.find({master.edge->get_layer_idx(), !master.edge->get_line_segment().get_is_horizontal()});
  if (perpendicular == index_.end()) {
    return;
  }

  std::vector<SpatialValue> candidates;
  std::vector<NearestRun> visible;
  visible.reserve(runs.size());
  for (auto& run : runs) {
    if (!same_net(run)) {
      visible.push_back(std::move(run));
      continue;
    }
    const auto& other = entries_[run.ids.front()];
    const auto low = std::min(master.x1, other.x1);
    const auto high = std::max(master.x0, other.x0);
    const Box gap(Point(low, run.lo), Point(high, run.hi));
    candidates.clear();
    if (low < high) {
      perpendicular->second.spatial.query(boost::geometry::index::intersects(gap), std::back_inserter(candidates));
    }
    std::sort(candidates.begin(), candidates.end(),
              [&](const auto& a, const auto& b) { return entries_[a.second].x0 < entries_[b.second].x0; });
    for (const auto& candidate : candidates) {
      const auto& bridge = entries_[candidate.second];
      const auto line = bridge.edge->get_capacitance_line();
      if (owner(*master.edge) != owner(*bridge.edge) || line.get_lower() > low || line.get_upper() < high) {
        continue;
      }
      const auto a = std::max(run.lo, bridge.x0);
      const auto b = std::min(run.hi, bridge.x1);
      if (a >= b) {
        continue;
      }
      if (run.lo < a) {
        visible.push_back({run.lo, a, run.ids});
      }
      visible.push_back({a, b, {}});
      run.lo = b;
    }
    if (run.lo < run.hi) {
      visible.push_back(std::move(run));
    }
  }
  runs = std::move(visible);
}

std::vector<GridNeighborhood::Piece> GridNeighborhood::pieces(ircx::TopoEdge& master, std::int64_t lo, std::int64_t hi,
                                                              double micron_per_dbu, bool record)
{
  if (record) {
    ++spans_;
    total_dbu_ += hi - lo;
  }

  auto& r = master.get_shape();
  const bool horiz = master.get_line_segment().get_is_horizontal();
  const auto mx0 = horiz ? boost::polygon::yl(r) : boost::polygon::xl(r);
  const auto mx1 = horiz ? boost::polygon::yh(r) : boost::polygon::xh(r);
  const auto& index = index_.at({master.get_layer_idx(), horiz});
  const double range = 8.0 / micron_per_dbu;

  std::vector<SpatialValue> candidates;
  index.spatial.query(boost::geometry::index::intersects(Box(Point(lo, mx0 - range), Point(hi, mx1 + range))),
                      std::back_inserter(candidates));

  std::vector<NearestItem> sides[2];
  std::vector<std::pair<std::int64_t, std::int64_t>> masks;
  const auto master_id = entry_ids_.at(&master);
  bool overlap = false;
  for (const auto& candidate : candidates) {
    const auto id = candidate.second;
    const auto& e = entries_[id];
    const auto line = e.edge->get_capacitance_line();
    if (e.edge == &master || line.get_lower() >= hi || line.get_upper() <= lo) {
      continue;
    }
    const int side = e.x1 <= mx0 ? 0 : (e.x0 >= mx1 ? 1 : -1);
    if (side < 0) {
      if (owner(*e.edge) == owner(master) && e.x0 == mx0 && e.x1 == mx1) {
        if (id < master_id) {
          masks.emplace_back(std::max<std::int64_t>(lo, line.get_lower()), std::min<std::int64_t>(hi, line.get_upper()));
        }
      } else {
        overlap = true;
      }
      continue;
    }
    const double gap = side == 0 ? mx0 - e.x1 : e.x0 - mx1;
    if (gap > range) {
      continue;
    }
    sides[side].push_back({line.get_lower(), line.get_upper(), id, e.x0, e.x1});
  }

  if (record && overlap) {
    ++overlap_spans_;
    overlap_dbu_ += hi - lo;
  }

  std::sort(sides[0].begin(), sides[0].end(), [](auto a, auto b) { return a.x1 != b.x1 ? a.x1 > b.x1 : a.id < b.id; });
  std::sort(sides[1].begin(), sides[1].end(), [](auto a, auto b) { return a.x0 != b.x0 ? a.x0 < b.x0 : a.id < b.id; });
  auto left = nearestRuns(lo, hi, sides[0]);
  auto right = nearestRuns(lo, hi, sides[1]);
  excludeBridges(entries_[master_id], left);
  excludeBridges(entries_[master_id], right);

  std::vector<Piece> out;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < left.size() && j < right.size()) {
    const auto a = std::max(left[i].lo, right[j].lo);
    const auto b = std::min(left[i].hi, right[j].hi);
    if (a < b) {
      Piece piece{a, b, {}, false, left[i].ids.size()};
      for (const auto& ids : {left[i].ids, right[j].ids}) {
        for (auto id : ids) {
          piece.neighbors.push_back(entries_[id].edge);
        }
      }
      out.push_back(std::move(piece));
    }
    const auto end = std::min(left[i].hi, right[j].hi);
    if (left[i].hi == end) {
      ++i;
    }
    if (right[j].hi == end) {
      ++j;
    }
  }

  if (!masks.empty()) {
    std::int64_t dup_dbu = 0;
    out = applyDuplicateMasks(out, masks, dup_dbu);
    if (record) {
      duplicate_dbu_ += dup_dbu;
    }
  }
  return out;
}

}  // namespace ircx::pattern
