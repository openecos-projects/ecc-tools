// SPDX-License-Identifier: MulanPSL-2.0
#include "IdbEcoInternal.hpp"

#include "idm.h"

namespace ieco {

using namespace idb_eco_detail;

namespace {

void collectLayerShapes(const std::vector<idb::IdbLayerShape*>& shapes,
                        const std::unordered_map<std::string, int32_t>& layer_name_to_idx,
                        std::vector<std::pair<int32_t, BoxDbu>>& out) {
  for (auto* ls : shapes) {
    if (!ls || !ls->get_layer()) continue;
    auto lit = layer_name_to_idx.find(ls->get_layer()->get_name());
    if (lit == layer_name_to_idx.end()) continue;
    const int32_t lidx = lit->second;
    for (auto* rc : ls->get_rect_list()) {
      if (!rc) continue;
      BoxDbu b{rc->get_low_x(), rc->get_low_y(), rc->get_high_x(), rc->get_high_y()};
      if (b.xh >= b.xl && b.yh >= b.yl) {
        out.emplace_back(lidx, b);
      }
    }
  }
}

uint32_t reconnectSuppliesForInstances(idb::IdbDesign* design,
                                       const std::vector<idb::IdbInstance*>& targets) {
  if (!design || targets.empty()) return 0;
  uint32_t reconnected = 0;
  const int32_t mat = design->materializeSpecialNetWildcardPinsForInstances(targets);
  if (mat > 0) reconnected += static_cast<uint32_t>(mat);

  auto* snets = design->get_special_net_list();
  if (!snets) return reconnected;

  idb::IdbSpecialNet* vdd_net = nullptr;
  idb::IdbSpecialNet* vss_net = nullptr;
  for (auto* sn : snets->get_net_list()) {
    if (!sn) continue;
    if (!vdd_net && sn->is_vdd()) vdd_net = sn;
    if (!vss_net && sn->is_vss()) vss_net = sn;
  }
  if (!vdd_net && !vss_net) return reconnected;

  for (auto* inst : targets) {
    if (!inst || !inst->get_pin_list()) continue;
    for (auto* pin : inst->get_pin_list()->get_pin_list()) {
      if (!pin || pin->get_special_net() != nullptr || !pin->get_term()) continue;
      auto* term = pin->get_term();
      if (vdd_net && term->is_power()) {
        if (design->connectPinToSpecialNet(pin, vdd_net)) ++reconnected;
      } else if (vss_net && term->is_ground()) {
        if (design->connectPinToSpecialNet(pin, vss_net)) ++reconnected;
      }
    }
  }
  return reconnected;
}

}  // namespace

void DesignView::Impl::loadFromIdb() {
  clearAll();
  ++idb_write_epoch;
  if (!idb_design || !idb_layout) return;

  // 1. Units, die, core
  design_name = idb_design->get_design_name();
  if (design_name.empty()) design_name = "top";
  if (auto* units = idb_design->get_units(); units && units->get_micron_dbu() > 0) {
    dbu_per_micron = units->get_micron_dbu();
  } else if (auto* lunits = idb_layout->get_units(); lunits && lunits->get_micron_dbu() > 0) {
    dbu_per_micron = lunits->get_micron_dbu();
  }

  if (auto* die = idb_layout->get_die()) {
    die_box = {die->get_llx(), die->get_lly(), die->get_urx(), die->get_ury()};
  }
  if (auto* core = idb_layout->get_core(); core && core->get_bounding_box()) {
    auto* bb = core->get_bounding_box();
    core_box = {bb->get_low_x(), bb->get_low_y(), bb->get_high_x(), bb->get_high_y()};
  } else {
    core_box = die_box;
  }

  // 2. Rows
  if (auto* idb_rows = idb_layout->get_rows()) {
    const auto& row_list = idb_rows->get_row_list();
    rows.reserve(row_list.size());
    for (auto* r : row_list) {
      if (!r || !r->get_site() || !r->get_original_coordinate()) continue;
      RowInfo ri;
      ri.id = static_cast<RowId>(rows.size());
      ri.origin_x = r->get_original_coordinate()->get_x();
      ri.origin_y = r->get_original_coordinate()->get_y();
      ri.site_count = r->get_site_count();
      ri.site_w = r->get_site()->get_width();
      ri.site_h = r->get_site()->get_height();
      ri.step_x = r->get_step_x() > 0 ? r->get_step_x() : ri.site_w;
      ri.orient = fromIdbOrient(r->get_orient());
      ri.site_name = r->get_site()->get_name();
      ri.horizontal = r->is_horizontal();
      if (row_height_dbu == 0 && ri.site_h > 0) row_height_dbu = ri.site_h;
      if (site_width_dbu == 0 && ri.site_w > 0) site_width_dbu = ri.site_w;
      rows.push_back(std::move(ri));
    }
  }

  // 2b. Routing layers & LEF default RC
  if (auto* idb_layers = idb_layout->get_layers()) {
    const double dbu_um = static_cast<double>(std::max(1, dbu_per_micron));
    int32_t idx = 0;
    for (auto* base_layer : idb_layers->get_routing_layers()) {
      auto* rl = dynamic_cast<idb::IdbLayerRouting*>(base_layer);
      if (!rl) continue;
      RoutingLayerInfo rli;
      rli.layer_index = idx++;
      rli.name = rl->get_name();
      rli.is_horizontal = rl->is_horizontal();
      rli.width_dbu = rl->get_width();
      rli.pitch_x_dbu = rl->get_pitch_x();
      rli.pitch_y_dbu = rl->get_pitch_y();
      rli.res_per_sq_ohm = std::max(0.0, rl->get_resistance());
      rli.area_cap_pf_per_um2 = std::max(0.0, rl->get_capacitance());
      rli.edge_cap_pf_per_um = std::max(0.0, rl->get_edge_capacitance());
      const double width_um =
          (rli.width_dbu > 0) ? (static_cast<double>(rli.width_dbu) / dbu_um) : 0.0;
      if (width_um > 0.0) {
        if (std::isfinite(rli.res_per_sq_ohm) && rli.res_per_sq_ohm > 0.0) {
          rli.res_ohm_per_m = (rli.res_per_sq_ohm / width_um) * 1e6;
        }
        if (std::isfinite(rli.area_cap_pf_per_um2) && std::isfinite(rli.edge_cap_pf_per_um)) {
          const double c_pf_per_um =
              width_um * rli.area_cap_pf_per_um2 + 2.0 * rli.edge_cap_pf_per_um;
          if (c_pf_per_um > 0.0) {
            rli.cap_f_per_m = c_pf_per_um * 1e-6;
          }
        }
      }
      routing_layer_name_to_idx[rli.name] = rli.layer_index;
      routing_layers.push_back(std::move(rli));
    }
  }
  if ((row_height_dbu == 0 || site_width_dbu == 0) && idb_layout->get_sites()) {
    if (auto* core_site = idb_layout->get_sites()->get_core_site()) {
      if (row_height_dbu == 0) row_height_dbu = core_site->get_height();
      if (site_width_dbu == 0) site_width_dbu = core_site->get_width();
    }
  }

  // 3. Placement blockages & regions
  if (auto* blks = idb_design->get_blockage_list()) {
    for (auto* blk : blks->get_blockage_list()) {
      if (!blk || !blk->is_palcement_blockage()) continue;
      for (auto* rc : blk->get_rect_list()) {
        if (!rc) continue;
        BoxDbu b{rc->get_low_x(), rc->get_low_y(), rc->get_high_x(), rc->get_high_y()};
        if (b.valid()) placement_blockages.push_back(b);
      }
    }
  }
  if (auto* regs = idb_design->get_region_list()) {
    has_regions = (regs->get_num() > 0);
  }

  // 4. Cell masters & per-term physical metal shapes
  std::unordered_map<idb::IdbCellMaster*, MasterId> raw_master_to_id;
  if (auto* mlist = idb_layout->get_cell_master_list()) {
    const auto& raw_masters = mlist->get_cell_master();
    masters.reserve(raw_masters.size());
    for (auto* m : raw_masters) {
      if (!m) continue;
      const MasterId mid = static_cast<MasterId>(masters.size());
      MasterRec mr;
      mr.raw = m;
      mr.name = m->get_name();
      mr.site_name = m->get_site() ? m->get_site()->get_name() : "";
      mr.size = {static_cast<int32_t>(m->get_width()), static_cast<int32_t>(m->get_height())};
      mr.master_class = classifyMaster(m);
      for (auto* term : m->get_term_list()) {
        if (!term) continue;
        if (term->get_type() == idb::IdbConnectType::kClock) mr.lef_sequential = true;
        TermRec tr;
        tr.name = term->get_name();
        tr.dir = fromIdbDir(term->get_direction());
        tr.local_offset = {term->get_average_position().get_x(),
                           term->get_average_position().get_y()};
        if (tr.local_offset.x == 0 && tr.local_offset.y == 0 && term->get_bounding_box()) {
          auto* tb = term->get_bounding_box();
          if (tb->get_high_x() > tb->get_low_x() || tb->get_high_y() > tb->get_low_y()) {
            tr.local_offset = {(tb->get_low_x() + tb->get_high_x()) / 2,
                               (tb->get_low_y() + tb->get_high_y()) / 2};
          }
        }
        for (auto* port : term->get_port_list()) {
          if (!port) continue;
          collectLayerShapes(port->get_layer_shape(), routing_layer_name_to_idx, tr.local_shapes);
        }
        tr.is_pg = isPowerOrGroundTerm(term);
        mr.term_map[tr.name] = static_cast<uint32_t>(mr.terms.size());
        mr.terms.push_back(std::move(tr));
      }
      name_to_master[mr.name] = mid;
      raw_master_to_id[m] = mid;
      masters.push_back(std::move(mr));
    }
  }

  // 5. IO Pins & their die-coordinate metal shapes
  std::unordered_map<idb::IdbPin*, PinId> raw_pin_to_id;
  if (auto* io_pins = idb_design->get_io_pin_list()) {
    for (auto* ipin : io_pins->get_pin_list()) {
      if (!ipin) continue;
      const PinId pid = static_cast<PinId>(pins.size());
      PinRec pr;
      pr.raw = ipin;
      pr.inst_id = kInvalidId;
      pr.net_id = kInvalidId;
      pr.pin_name = ipin->get_pin_name();
      pr.term_name = ipin->get_term() ? ipin->get_term_name() : pr.pin_name;
      pr.dir = ipin->get_term() ? fromIdbDir(ipin->get_term()->get_direction()) : PinDir::kInout;
      if (ipin->get_average_coordinate()) {
        pr.io_loc = {ipin->get_average_coordinate()->get_x(),
                     ipin->get_average_coordinate()->get_y()};
      } else if (ipin->get_location()) {
        pr.io_loc = {ipin->get_location()->get_x(), ipin->get_location()->get_y()};
      }
      collectLayerShapes(ipin->get_port_box_list(), routing_layer_name_to_idx, pr.io_shapes);
      pr.is_io = true;
      pr.alive = true;
      raw_pin_to_id[ipin] = pid;
      pins.push_back(std::move(pr));
    }
  }

  // 6. Instances & their non-PG signal pins
  if (auto* ilist = idb_design->get_instance_list()) {
    const auto& raw_insts = ilist->get_instance_list();
    insts.reserve(raw_insts.size() + 256);
    for (auto* inst : raw_insts) {
      if (!inst) continue;
      const InstId iid = static_cast<InstId>(insts.size());
      InstRec ir;
      ir.raw = inst;
      ir.name = inst->get_name();
      auto mit = raw_master_to_id.find(inst->get_cell_master());
      ir.master_id = (mit != raw_master_to_id.end()) ? mit->second : kInvalidId;
      if (inst->get_coordinate()) {
        ir.loc = {inst->get_coordinate()->get_x(), inst->get_coordinate()->get_y()};
      }
      ir.orient = fromIdbOrient(inst->get_orient());
      ir.status = fromIdbStatus(inst->get_status());
      if (inst->has_halo() && inst->get_halo()) {
        auto* h = inst->get_halo();
        ir.raw_halo = {h->get_extend_lef(), h->get_extend_bottom(),
                       h->get_extend_right(), h->get_extend_top()};
      }
      ir.alive = true;
      ir.in_idb = true;
      ir.is_sequential = inst->is_flip_flop();
      if (auto* plist = inst->get_pin_list()) {
        for (auto* p : plist->get_pin_list()) {
          if (!p) continue;
          if (p->get_term() && isPowerOrGroundTerm(p->get_term())) continue;
          const PinId pid = static_cast<PinId>(pins.size());
          PinRec pr;
          pr.raw = p;
          pr.inst_id = iid;
          pr.net_id = kInvalidId;
          pr.pin_name = p->get_pin_name();
          pr.term_name = p->get_term() ? p->get_term_name() : pr.pin_name;
          pr.dir = p->get_term() ? fromIdbDir(p->get_term()->get_direction()) : PinDir::kUnknown;
          pr.is_io = false;
          pr.alive = true;
          raw_pin_to_id[p] = pid;
          ir.pins.push_back(pid);
          pins.push_back(std::move(pr));
        }
      }
      name_to_inst[ir.name] = iid;
      ++alive_inst_count;
      insts.push_back(std::move(ir));
    }
  }

  // 7. Nets & exact pin ordering
  if (auto* nlist = idb_design->get_net_list()) {
    const auto& raw_nets = nlist->get_net_list();
    nets.reserve(raw_nets.size() + 256);
    for (auto* net : raw_nets) {
      if (!net) continue;
      const NetId nid = static_cast<NetId>(nets.size());
      NetRec nr;
      nr.raw = net;
      nr.name = net->get_net_name();
      nr.alive = true;
      nr.in_idb = true;
      nr.is_clock = net->is_clock();
      if (auto* io_pins = net->get_io_pins()) {
        for (auto* p : io_pins->get_pin_list()) {
          auto pit = raw_pin_to_id.find(p);
          if (pit != raw_pin_to_id.end()) {
            const PinId pid = pit->second;
            pins[pid].net_pin_idx = static_cast<uint32_t>(nr.pins.size());
            nr.pins.push_back(pid);
            pins[pid].net_id = nid;
            const auto& pr = pins[pid];
            if (nr.cached_driver == kInvalidId &&
                (pr.dir == PinDir::kInput || pr.dir == PinDir::kInout)) {
              nr.cached_driver = pid;
            }
          }
        }
      }
      if (auto* inst_pins = net->get_instance_pin_list()) {
        nr.pins.reserve(nr.pins.size() + inst_pins->get_pin_list().size());
        for (auto* p : inst_pins->get_pin_list()) {
          auto pit = raw_pin_to_id.find(p);
          if (pit != raw_pin_to_id.end()) {
            const PinId pid = pit->second;
            pins[pid].net_pin_idx = static_cast<uint32_t>(nr.pins.size());
            nr.pins.push_back(pid);
            pins[pid].net_id = nid;
            if (pins[pid].dir == PinDir::kOutput &&
                (nr.cached_driver == kInvalidId || pins[nr.cached_driver].is_io)) {
              nr.cached_driver = pid;
            }
          }
        }
      }
      nr.driver_cache_valid = true;
      name_to_net[nr.name] = nid;
      ++alive_net_count;
      nets.push_back(std::move(nr));
    }
  }
}

// ============================================================================
// Lifecycle & Exclusive-Writer iDB Sync Bridge
// ============================================================================

bool DesignView::attach(idb::IdbDesign* design, idb::IdbLayout* layout) {
  if (!design || !layout) return false;
  impl_->idb_design = design;
  impl_->idb_layout = layout;
  impl_->attached = true;
  impl_->loadFromIdb();
  bus_.emitFullResync();
  return true;
}

bool DesignView::attachFromCurrentIdm() {
  return attach(dmInst->get_idb_design(), dmInst->get_idb_layout());
}

bool DesignView::resyncFromIdb() {
  if (!impl_->attached || !impl_->idb_design || !impl_->idb_layout) return false;
  std::vector<const void*> prev_owner_order;
  prev_owner_order.reserve(impl_->seq_override_layers.size());
  for (const auto& layer : impl_->seq_override_layers) {
    if (layer.owner != nullptr) prev_owner_order.push_back(layer.owner);
  }

  impl_->loadFromIdb();
  bus_.emitFullResync();

  // Keep manual overrides first, then surviving backends in their original order.
  auto owner_rank = [&prev_owner_order](const void* owner) -> size_t {
    if (owner == nullptr) return 0;
    const auto it = std::find(prev_owner_order.begin(), prev_owner_order.end(), owner);
    return 1 + (it - prev_owner_order.begin());
  };
  auto& layers = impl_->seq_override_layers;
  std::stable_sort(layers.begin(), layers.end(), [&](const auto& a, const auto& b) {
    return owner_rank(a.owner) < owner_rank(b.owner);
  });
  impl_->recomputeMasterSequentialOverrides();
  return true;
}

uint64_t DesignView::idbWriteEpoch() const {
  return impl_->idb_write_epoch;
}

PublicationPolicy DesignView::publicationPolicy() const {
  return (impl_->speculative_no_publish_depth > 0) ? PublicationPolicy::kSpeculativeNoPublish
                                                   : PublicationPolicy::kNormal;
}

bool DesignView::isSpeculativeNoPublish() const {
  return impl_->speculative_no_publish_depth > 0;
}

void DesignView::pushSpeculativeNoPublish() {
  ++impl_->speculative_no_publish_depth;
}

void DesignView::popSpeculativeNoPublish() {
  if (impl_->speculative_no_publish_depth > 0) {
    --impl_->speculative_no_publish_depth;
  }
}

bool DesignView::flushDirtyToIdb(std::vector<std::string>* out_dirty_net_names,
                                 bool* out_any_idb_mutated) {
  if (out_any_idb_mutated) *out_any_idb_mutated = false;
  if (impl_->speculative_no_publish_depth > 0) return false;
  if (!impl_->attached || !impl_->idb_design || !impl_->idb_layout) return false;
  auto* design = impl_->idb_design;
  bool any_mutated = false;

  std::vector<InstId> dirty_insts(impl_->dirty_flush_insts.begin(), impl_->dirty_flush_insts.end());
  std::sort(dirty_insts.begin(), dirty_insts.end());
  impl_->dirty_flush_insts.clear();

  std::unordered_set<NetId> dirty_net_set = std::move(impl_->dirty_flush_nets);
  impl_->dirty_flush_nets.clear();

  std::vector<PinId> floating_pins(impl_->dirty_floating_pins.begin(),
                                   impl_->dirty_floating_pins.end());
  impl_->dirty_floating_pins.clear();

  std::unordered_set<std::string> touched_net_names;
  std::unordered_set<NetId> newly_created_nets;
  std::vector<idb::IdbInstance*> supply_targets;

  // 1. Delete tombstoned instances first (disconnects their pins safely in iDB).
  for (InstId iid : dirty_insts) {
    if (iid >= impl_->insts.size()) continue;
    auto& ir = impl_->insts[iid];
    if (!ir.alive && ir.in_idb) {
      if (ir.raw != nullptr) {
        design->removeInstanceSafe(ir.name);
        ir.raw = nullptr;
        any_mutated = true;
      }
      for (PinId pid : ir.pins) {
        if (pid < impl_->pins.size()) impl_->pins[pid].raw = nullptr;
      }
      ir.in_idb = false;
      ir.dirty_idb = false;
    } else if (!ir.alive) {
      ir.dirty_idb = false;
    }
  }

  // 2. Delete tombstoned nets & create/update alive dirty nets.
  std::vector<NetId> initial_dirty_nets(dirty_net_set.begin(), dirty_net_set.end());
  std::sort(initial_dirty_nets.begin(), initial_dirty_nets.end());
  for (NetId nid : initial_dirty_nets) {
    if (nid >= impl_->nets.size()) continue;
    auto& nr = impl_->nets[nid];
    if (!nr.alive) {
      if (nr.in_idb) {
        if (nr.raw != nullptr) {
          touched_net_names.insert(nr.name);
          design->removeNetSafe(nr.name);
          nr.raw = nullptr;
          any_mutated = true;
        }
        nr.in_idb = false;
      }
      nr.dirty_idb = false;
      dirty_net_set.erase(nid);
      continue;
    }
    if (nr.raw == nullptr) {
      nr.raw = design->createOrFindNet(
          nr.name, nr.is_clock ? idb::IdbConnectType::kClock : idb::IdbConnectType::kSignal,
          idb::IdbCreatePolicy::kReturnExisting);
      nr.in_idb = (nr.raw != nullptr);
      nr.dirty_idb = true;
      if (nr.raw != nullptr) {
        newly_created_nets.insert(nid);
        any_mutated = true;
      }
    } else if (nr.dirty_idb) {
      if (nr.raw->is_clock() != nr.is_clock) {
        nr.raw->set_connect_type(nr.is_clock ? idb::IdbConnectType::kClock
                                             : idb::IdbConnectType::kSignal);
        any_mutated = true;
      }
    }
  }

  // 3. Create new alive instances and sync masters/locations/orientations (skipping no-op diffs).
  for (InstId iid : dirty_insts) {
    if (iid >= impl_->insts.size()) continue;
    auto& ir = impl_->insts[iid];
    if (!ir.alive || !impl_->isValidMaster(ir.master_id)) continue;
    const auto& mr = impl_->masters[ir.master_id];
    if (ir.raw == nullptr) {
      ir.raw = design->createInstance(
          ir.name, mr.name, idb::IdbInstanceType::kNetlist, toIdbStatus(ir.status),
          toIdbOrient(ir.orient), ir.loc.x, ir.loc.y, idb::IdbCreatePolicy::kReturnExisting);
      ir.in_idb = (ir.raw != nullptr);
      ir.dirty_idb = false;
      if (ir.raw) {
        any_mutated = true;
        supply_targets.push_back(ir.raw);
        for (PinId pid : ir.pins) {
          if (pid >= impl_->pins.size() || !impl_->pins[pid].alive) continue;
          auto* rpin = ir.raw->get_pin_by_term(impl_->pins[pid].term_name);
          if (!rpin) rpin = ir.raw->get_pin(impl_->pins[pid].pin_name);
          impl_->pins[pid].raw = rpin;
          if (impl_->pins[pid].net_id != kInvalidId &&
              impl_->pins[pid].net_id < impl_->nets.size()) {
            impl_->nets[impl_->pins[pid].net_id].dirty_idb = true;
            dirty_net_set.insert(impl_->pins[pid].net_id);
          }
        }
      }
    } else if (ir.dirty_idb) {
      const bool master_changed = (ir.raw->get_cell_master() != mr.raw);
      if (master_changed) {
        design->replaceInstanceMaster(ir.name, mr.name, /*preserve_connection=*/false);
        any_mutated = true;
        supply_targets.push_back(ir.raw);
        for (PinId pid : ir.pins) {
          if (pid >= impl_->pins.size() || !impl_->pins[pid].alive) continue;
          auto* rpin = ir.raw->get_pin_by_term(impl_->pins[pid].term_name);
          if (!rpin) rpin = ir.raw->get_pin(impl_->pins[pid].pin_name);
          impl_->pins[pid].raw = rpin;
          if (impl_->pins[pid].net_id != kInvalidId &&
              impl_->pins[pid].net_id < impl_->nets.size()) {
            impl_->nets[impl_->pins[pid].net_id].dirty_idb = true;
            dirty_net_set.insert(impl_->pins[pid].net_id);
          }
        }
      }
      const auto desired_status = toIdbStatus(ir.status);
      const auto desired_orient = toIdbOrient(ir.orient);
      const bool status_changed = (ir.raw->get_status() != desired_status);
      const bool orient_changed =
          (ir.status != PlacementStatus::kUnplaced && ir.raw->get_orient() != desired_orient);
      const bool loc_changed =
          (ir.status != PlacementStatus::kUnplaced &&
           (!ir.raw->get_coordinate() || ir.raw->get_coordinate()->get_x() != ir.loc.x ||
            ir.raw->get_coordinate()->get_y() != ir.loc.y));
      if (master_changed || status_changed || orient_changed || loc_changed) {
        if (ir.status != PlacementStatus::kUnplaced) {
          design->placeInstance(ir.name, ir.loc.x, ir.loc.y, desired_orient, desired_status);
        } else {
          ir.raw->set_status(idb::IdbPlacementStatus::kUnplaced);
        }
        any_mutated = true;
      }
      ir.dirty_idb = false;
    }
  }

  // 4. Disconnect any alive floating pins whose iDB pin still points to a net.
  for (PinId pid : floating_pins) {
    if (pid >= impl_->pins.size()) continue;
    auto& pr = impl_->pins[pid];
    if (!pr.alive || pr.raw == nullptr) continue;
    if (pr.net_id == kInvalidId && pr.raw->get_net() != nullptr) {
      touched_net_names.insert(pr.raw->get_net()->get_net_name());
      design->disconnectPinFromNet(pr.raw);
      any_mutated = true;
    }
  }

  // 5. Synchronize dirty nets (including any newly dirtied by master swaps) with exact pin order,
  //    skipping nets whose live iDB pin connectivity is already identical (e.g. rolled-back trials).
  std::vector<NetId> sync_nets(dirty_net_set.begin(), dirty_net_set.end());
  std::sort(sync_nets.begin(), sync_nets.end());
  for (NetId nid : sync_nets) {
    if (nid >= impl_->nets.size()) continue;
    auto& nr = impl_->nets[nid];
    if (!nr.alive || !nr.dirty_idb) continue;
    bool just_created = newly_created_nets.contains(nid);
    if (nr.raw == nullptr) {
      nr.raw = design->createOrFindNet(
          nr.name, nr.is_clock ? idb::IdbConnectType::kClock : idb::IdbConnectType::kSignal,
          idb::IdbCreatePolicy::kReturnExisting);
      nr.in_idb = (nr.raw != nullptr);
      if (nr.raw != nullptr) {
        just_created = true;
        any_mutated = true;
      }
    }
    if (nr.raw == nullptr) continue;

    if (!just_created) {
      std::vector<idb::IdbPin*> desired_io;
      std::vector<idb::IdbPin*> desired_inst;
      desired_inst.reserve(nr.pins.size());
      for (PinId pid : nr.pins) {
        if (!impl_->isValidPin(pid)) continue;
        auto* rpin = impl_->pins[pid].raw;
        if (!rpin) continue;
        if (impl_->pins[pid].is_io) desired_io.push_back(rpin);
        else desired_inst.push_back(rpin);
      }
      auto* cur_io_list = nr.raw->get_io_pins();
      auto* cur_inst_list = nr.raw->get_instance_pin_list();
      const bool io_same =
          cur_io_list ? (cur_io_list->get_pin_list() == desired_io) : desired_io.empty();
      const bool inst_same =
          cur_inst_list ? (cur_inst_list->get_pin_list() == desired_inst) : desired_inst.empty();
      if (io_same && inst_same) {
        nr.dirty_idb = false;
        continue;
      }
    }

    design->disconnectAllPinsFromNet(nr.raw);
    for (PinId pid : nr.pins) {
      if (!impl_->isValidPin(pid)) continue;
      auto* rpin = impl_->pins[pid].raw;
      if (rpin != nullptr) {
        design->connectPinToNet(rpin, nr.raw);
      }
    }
    touched_net_names.insert(nr.name);
    any_mutated = true;
    nr.dirty_idb = false;
  }

  // 6. Reconnect power/ground SpecialNet supplies only on created/swapped instances (O(|dirty|)).
  if (!supply_targets.empty()) {
    reconnectSuppliesForInstances(design, supply_targets);
  }

  if (any_mutated) {
    ++impl_->idb_write_epoch;
  }
  if (out_any_idb_mutated) {
    *out_any_idb_mutated = any_mutated;
  }

  if (out_dirty_net_names) {
    std::vector<std::string> sorted_names(touched_net_names.begin(), touched_net_names.end());
    std::sort(sorted_names.begin(), sorted_names.end());
    out_dirty_net_names->insert(out_dirty_net_names->end(),
                                std::make_move_iterator(sorted_names.begin()),
                                std::make_move_iterator(sorted_names.end()));
  }
  return true;
}

bool DesignView::flushToIdb() {
  return flushDirtyToIdb(nullptr, nullptr);
}

void DesignView::detach() {
  if (!impl_->attached) return;
  while (!impl_->tx_stack.empty()) {
    rollbackTransaction(impl_->tx_stack.back().tx_id);
  }
  impl_->clearAll();
  impl_->idb_design = nullptr;
  impl_->idb_layout = nullptr;
  impl_->attached = false;
}

void DesignView::flushAndDetach() {
  if (!impl_->attached) return;
  while (!impl_->tx_stack.empty()) {
    rollbackTransaction(impl_->tx_stack.back().tx_id);
  }
  if (impl_->speculative_no_publish_depth == 0) {
    flushToIdb();
  }
  detach();
}

uint32_t DesignView::reconnectSupplies() {
  if (impl_->speculative_no_publish_depth > 0) return 0;
  if (!impl_->attached || !impl_->idb_design) return 0;
  auto* design = impl_->idb_design;
  auto* ilist = design->get_instance_list();
  if (!ilist) {
    const int32_t mat = design->materializeAllSpecialNetWildcardPins();
    return mat > 0 ? static_cast<uint32_t>(mat) : 0;
  }
  return reconnectSuppliesForInstances(design, ilist->get_instance_list());
}

uint32_t DesignView::markExternalPadOnlyNetsDontTouch() {
  uint32_t marked = 0;
  for (NetId nid = 0; nid < impl_->nets.size(); ++nid) {
    if (!impl_->nets[nid].alive) continue;
    const auto& npins = impl_->nets[nid].pins;
    if (npins.empty()) continue;
    bool all_pad_or_io = true;
    bool has_inout_io = false;
    for (PinId pid : npins) {
      if (!impl_->isValidPin(pid)) continue;
      const auto& pr = impl_->pins[pid];
      if (pr.is_io) {
        if (pr.dir == PinDir::kInout) has_inout_io = true;
        continue;
      }
      if (impl_->isValidInst(pr.inst_id) && isMasterPad(impl_->insts[pr.inst_id].master_id)) {
        continue;
      }
      all_pad_or_io = false;
      break;
    }
    if ((all_pad_or_io || has_inout_io) && !impl_->nets[nid].dont_touch) {
      setDontTouchNet(nid, true);
      ++marked;
    }
  }
  return marked;
}

}  // namespace ieco
