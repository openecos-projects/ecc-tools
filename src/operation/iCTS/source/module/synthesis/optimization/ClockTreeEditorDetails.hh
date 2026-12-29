// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockTreeEditorDetails.hh @brief Shared edit transaction state. */
#pragma once

#include "ClockTreeModel.hh"

namespace icts::optimization {

struct ClockTreeModel::Trial
{
  ClockTreeModel* tree;
  std::size_t original_size;
  std::vector<std::pair<NodeId, Branch>> saved;
  std::vector<SavedWindow> saved_windows;
  std::set<NodeId> roots;
  std::vector<NodeId> changed_arrivals;
  std::vector<NodeId> changed_route_drivers;
  bool verified_wide_forks = false;

  // Slots are one-based: positive for physical snapshots, negative for
  // ancestors whose only change is a new immutable timing window.
  explicit Trial(ClockTreeModel& model) : tree(&model), original_size(model._nodes.size())
  {
    if (model._saved_slots.size() < original_size) {
      model._saved_slots.resize(original_size);
    }
  }

  auto clearSlots() -> void
  {
    for (const auto& entry : saved) {
      tree->_saved_slots[entry.first] = 0;
    }
    for (const auto& entry : saved_windows) {
      tree->_saved_slots[entry.id] = 0;
    }
  }

  ~Trial() { clearSlots(); }

  auto save(NodeId id) -> void
  {
    if (id < original_size && tree->_saved_slots[id] == 0) {
      saved.emplace_back(id, tree->_nodes[id]);
      tree->_saved_slots[id] = std::ssize(saved);
    }
  }

  auto saveWindow(NodeId id) -> void
  {
    if (id < original_size && tree->_saved_slots[id] == 0) {
      const auto& node = tree->_nodes[id];
      saved_windows.push_back({id, node.downstream_window, node.timing_revision});
      tree->_saved_slots[id] = -std::ssize(saved_windows);
    }
  }

  [[nodiscard]] auto original(NodeId id) const -> const Branch&
  {
    const auto slot = id < original_size ? tree->_saved_slots[id] : 0;
    return slot > 0 ? saved[slot - 1].second : tree->_nodes[id];
  }

  [[nodiscard]] auto preservesPinAccess(NodeId id) const -> bool
  {
    const auto& routing = *tree->_environment->routing;
    const auto& nodes = tree->_nodes;
    const auto& driver = nodes[id].driverData();
    const auto& previous = original(id).driverData();
    const auto resized_in_place = [&](NodeId stage) {
      const auto& old = original(stage).driverData();
      const auto& next = nodes[stage].driverData();
      return old.cell != next.cell && old.placement && next.placement && old.placement->origin == next.placement->origin
             && old.placement->orientation == next.placement->orientation;
    };
    const bool same_loads = id < original_size && driver.children == previous.children;
    const bool same_output = driver.output == previous.output;
    bool pin_offsets_only = same_loads && (same_output || resized_in_place(id));
    double before = 0.0;
    double after = 0.0;
    // An unobstructed Manhattan bend does not imply a clear direct segment.
    // Unchanged edges cancel. A new edge has no inherited crossing budget.
    for (const auto child : driver.children) {
      const auto& prior = original(child);
      const bool existing = id < original_size && child < original_size && prior.parent == id;
      const bool same_input = prior.input == nodes[child].input;
      if (existing && same_output && same_input) {
        continue;
      }
      const double old_length = existing ? routing.pinAccessCrossingUm(previous.output, prior.input) : 0.0;
      const double length = routing.pinAccessCrossingUm(driver.output, nodes[child].input);
      if (old_length == 0.0 && length > 0.0) {
        return false;
      }
      before += old_length;
      after += length;
      pin_offsets_only &= same_input || resized_in_place(child);
    }
    if (pin_offsets_only || after <= before) {
      return true;
    }
    if (!same_loads && id < original_size) {
      for (const auto child : previous.children) {
        if (!nodes[child].active || nodes[child].parent != id) {
          before += routing.pinAccessCrossingUm(previous.output, original(child).input);
        }
      }
    }
    const auto roundoff = std::numeric_limits<double>::epsilon() * (previous.children.size() + driver.children.size()) * std::max(before, after);
    return after <= before + roundoff;
  }

  [[nodiscard]] auto originalWindow(NodeId id) const -> TimingWindow
  {
    const auto slot = id < original_size ? tree->_saved_slots[id] : 0;
    if (slot < 0 && saved_windows[-slot - 1].window) {
      return *saved_windows[-slot - 1].window;
    }
    return original(id).localWindow();
  }

  auto finish(bool accepted) -> void
  {
    if (!accepted) {
      for (auto& [id, original] : saved) {
        tree->_nodes[id] = std::move(original);
      }
      for (const auto& window : saved_windows) {
        window.restore(tree->_nodes[window.id]);
      }
      tree->_nodes.resize(original_size);
      if (!tree->_path_route_delays.empty()) {
        tree->_path_route_delays.resize(original_size);
        for (const auto& entry : saved) {
          tree->_path_route_delays[entry.first] = tree->stageRouteDelay(entry.first);
        }
      }
    }
    for (const auto id : roots) {
      tree->indexRoot(id, true);
    }
  }
};

struct ClockTreeModel::EditContext
{
  SizingCache* sizing_cache;
  std::span<const std::pair<NodeId, Branch>> replacements;
  NodeId focus = kNoNode;
  NodeId source = kNoNode;
  Objective objective = Objective::kMargin;
  InsertionTrial* insertion = nullptr;
  const TimingWindow* recovery_baseline = nullptr;
  CutTrial* cut = nullptr;
  std::span<const NodeId> padded;
  std::span<const TimingWindow> padding_limits;
  double next_area = 0.0;
  bool strict_recovery = false;
  bool before_skew_balance = false;
  bool repair = false;
  TimingWindow before{};
  TimingWindow old_focus{};
  std::vector<TimingWindow> old_padded;
  double old_utilization = 0.0;
  std::optional<TimingWindow> before_coupled = std::nullopt;
  std::set<NodeId> primary;
  std::set<NodeId> affected;
  std::map<NodeId, std::shared_ptr<const NetTiming>> previous;
  std::map<NodeId, double> critical_drivers;
  std::map<NodeId, TimingWindow> route_limits;
  double old_wire = 0.0;
  double new_wire = 0.0;
  bool insertion_exceeds_robust_slew = false;
};

}  // namespace icts::optimization
