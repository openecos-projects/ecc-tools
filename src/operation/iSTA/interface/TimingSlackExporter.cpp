// SPDX-License-Identifier: MulanPSL-2.0
#include <stdexcept>
#include <utility>

#include "DataManager.hpp"
#include "ReportPathContext.hpp"
#include "STAInterface.hpp"

namespace ista {
namespace {
TimingSlackData slackRow(ReportPathContext& context, const std::string& group, const std::string& endpoint, TimingPath& path)
{
  auto summary = context.summarize(path);
  TimingSlackData row;
  row.path_group = group;
  row.startpoint = path.get_start_point();
  row.endpoint = endpoint;
  row.analysis_type = std::move(summary.analysis_type);
  row.check = std::move(summary.check);
  row.launch_clock = std::move(summary.launch_clock);
  row.capture_clock = std::move(summary.capture_clock);
  row.slack = summary.slack;
  row.arrival = summary.arrival;
  row.required = summary.required;

  // Expand only the current path. Preserve both deferred storage and any
  // caller edits to an already materialized list.
  std::vector<TimingPathPoint> expanded;
  const bool deferred = path.hasDeferredPoints();
  if (deferred)
    expanded = path.traceStorage()->expand(path.traceTail());
  auto& points = deferred ? expanded : path.get_point_list();
  row.points.reserve(points.size());
  for (auto& point : points)
    row.points.push_back({point.get_pin_name(), point.get_arc_name(), point.get_cell_name(), point.get_arc_delay(), point.get_arrival()});
  return row;
}
}  // namespace

void STAInterface::visitSlackData(const std::function<void(TimingSlackData&&)>& visit)
{
  if (!isTimingReady())
    throw std::runtime_error("slack export requires a current timing analysis");
  auto& database = STADM.getDatabase();
  ReportPathContext context(database);
  for (auto& group : database.pathGroups())
    for (auto& [endpoint, paths] : group.endpointPaths())
      for (auto& path : paths)
        visit(slackRow(context, group.name(), endpoint, path));
}

std::vector<TimingSlackData> STAInterface::exportSlackData()
{
  std::vector<TimingSlackData> rows;
  visitSlackData([&](TimingSlackData&& row) { rows.push_back(std::move(row)); });
  return rows;
}
}  // namespace ista
