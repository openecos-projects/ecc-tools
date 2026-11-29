// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"
#include "eccdb_packs.h"
#include "session/ClockTreePack.h"
#include "session/SignoffDrcPack.h"

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

template <class Pack>
eccdb_status_t clearPack(eccdb_db_t* key)
{
  return withDb(key, [&](Db& db) {
    if (auto* pack = db.chip().findPack<Pack>()) {
      pack->clear();
      ++db.revision;
    }
  });
}

template <class Native, class C, class Convert>
eccdb_status_t clockSlice(const eccdb_db_t* key, uint64_t first, uint32_t count, C* out, std::vector<Native> ClockTreePack::*member,
                          Convert convert)
{
  return withDb(key, [&](Db& db) {
    require(count == 0 || out, "clock tree output pointer is null");
    const auto* pack = db.readPacks().findPack<ClockTreePack>();
    const uint64_t size = pack ? (pack->*member).size() : 0;
    found(first <= size && count <= size - first, "clock tree slice is out of range");
    if (!count)
      return;
    const auto& rows = pack->*member;
    const std::string_view strings = pack->strings;
    const auto str = [strings](uint32_t offset, uint32_t length) {
      if (!length)
        return eccdb_str_view_t{};
      require(offset <= strings.size() && length <= strings.size() - offset, "invalid clock tree string range", ECCDB_ERR_SCHEMA_MISMATCH);
      return view(strings.substr(offset, length));
    };
    for (uint32_t i = 0; i < count; ++i)
      out[i] = convert(rows[first + i], str);
  });
}

}  // namespace

eccdb_status_t eccdb_drc_pack_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto* pack = db.readPacks().findPack<SignoffDrcPack>();
    output(out) = pack ? count32(pack->violations.size()) : 0;
  });
}

eccdb_status_t eccdb_drc_pack_get(const eccdb_db_t* key, uint32_t index, eccdb_drc_violation_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto& chip = db.readPacks();
    const auto* pack = chip.findPack<SignoffDrcPack>();
    found(pack, "DRC pack is unavailable");
    const auto& row = pack->violations.at(index);
    output(out) = {rect(row.bounds),
                   view(chip.symbols().view(row.type)),
                   view(chip.symbols().view(row.layer)),
                   row.net_indices.data(),
                   count32(row.net_indices.size()),
                   row.required_size,
                   static_cast<uint8_t>(row.is_routing)};
  });
}

eccdb_status_t eccdb_drc_pack_add_violation(eccdb_db_t* key, const eccdb_drc_violation_t* row)
{
  return withDb(key, [&](Db& db) {
    require(row && (row->net_count == 0 || row->net_indices) && row->is_routing <= 1, "invalid DRC violation");
    SignoffDrcViolation violation;
    violation.bounds = rect(row->bounds);
    const std::string type(name(row->type)), layer(name(row->layer));
    if (row->net_count)
      violation.net_indices.assign(row->net_indices, row->net_indices + row->net_count);
    violation.required_size = row->required_size;
    violation.is_routing = row->is_routing != 0;
    auto& chip = db.chip();
    violation.type = chip.symbols().intern(type);
    violation.layer = chip.symbols().intern(layer);
    if (auto* pack = chip.findPack<SignoffDrcPack>()) {
      pack->violations.push_back(std::move(violation));
      pack->markChanged();
    } else {
      auto created = std::make_unique<SignoffDrcPack>();
      created->violations.push_back(std::move(violation));
      created->markChanged();
      chip.attachPack(std::move(created));
    }
    ++db.revision;
  });
}

eccdb_status_t eccdb_drc_pack_clear(eccdb_db_t* key)
{
  return clearPack<SignoffDrcPack>(key);
}

eccdb_status_t eccdb_clock_tree_pack_summary(const eccdb_db_t* key, eccdb_clock_tree_summary_t* out)
{
  return withDb(key, [&](Db& db) {
    auto& summary = output(out);
    summary = {};
    if (const auto* pack = db.readPacks().findPack<ClockTreePack>()) {
      const auto& meta = pack->meta;
      summary
          = {meta.schema_version, meta.dbu_per_micron, meta.stage,         meta.status,        meta.analysis_source, meta.flags,
             pack->clocks.size(), pack->roots.size(),  pack->nodes.size(), pack->edges.size(), pack->timing.size(),  meta.temperature_c};
    }
  });
}

eccdb_status_t eccdb_clock_tree_pack_clear(eccdb_db_t* key)
{
  return clearPack<ClockTreePack>(key);
}

eccdb_status_t eccdb_clock_tree_pack_clocks(const eccdb_db_t* key, uint64_t first, uint32_t count, eccdb_clock_t* out)
{
  return clockSlice(key, first, count, out, &ClockTreePack::clocks, [](const ClockRecord& r, const auto& str) {
    return eccdb_clock_t{r.clock_id,
                         r.master_clock_id,
                         r.root_node_first,
                         r.root_node_count,
                         r.node_first,
                         r.node_count,
                         r.edge_first,
                         r.edge_count,
                         r.sink_count,
                         r.flags,
                         r.source_edge,
                         str(r.name_offset, r.name_size),
                         str(r.diagnostics_offset, r.diagnostics_size)};
  });
}

eccdb_status_t eccdb_clock_tree_pack_roots(const eccdb_db_t* key, uint64_t first, uint32_t count, uint32_t* out)
{
  return clockSlice(key, first, count, out, &ClockTreePack::roots, [](uint32_t r, const auto&) { return r; });
}

eccdb_status_t eccdb_clock_tree_pack_nodes(const eccdb_db_t* key, uint64_t first, uint32_t count, eccdb_clock_node_t* out)
{
  return clockSlice(key, first, count, out, &ClockTreePack::nodes, [](const ClockNodeRecord& r, const auto& str) {
    return eccdb_clock_node_t{r.node_id,
                              r.clock_id,
                              r.owner_index,
                              r.kind,
                              r.flags,
                              {r.x, r.y},
                              str(r.instance_offset, r.instance_size),
                              str(r.pin_offset, r.pin_size),
                              str(r.master_offset, r.master_size)};
  });
}

eccdb_status_t eccdb_clock_tree_pack_edges(const eccdb_db_t* key, uint64_t first, uint32_t count, eccdb_clock_edge_t* out)
{
  return clockSlice(key, first, count, out, &ClockTreePack::edges, [](const ClockEdgeRecord& r, const auto& str) {
    return eccdb_clock_edge_t{r.edge_id,
                              r.from_node,
                              r.to_node,
                              r.kind,
                              r.polarity,
                              r.flags,
                              r.object_ref,
                              str(r.net_offset, r.net_size),
                              str(r.cell_offset, r.cell_size)};
  });
}

eccdb_status_t eccdb_clock_tree_pack_timings(const eccdb_db_t* key, uint64_t first, uint32_t count, eccdb_clock_timing_t* out)
{
  return clockSlice(key, first, count, out, &ClockTreePack::timing, [](const ClockTimingRecord& r, const auto& str) {
    return eccdb_clock_timing_t{r.node_id,    r.predecessor_node, r.flags,   r.source_edge,
                                r.local_edge, r.arrival_ns,       r.slew_ns, str(r.scenario_offset, r.scenario_size)};
  });
}
