// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"
#include "connectivity/ConnectivityService.h"
#include "eccdb_design.h"
#include "instance/InstanceService.h"

using namespace eccdb;
using namespace eccdb::c_api;

DesignInstanceId eccdb::c_api::instanceId(Db& db, uint64_t token)
{
  const auto id = nativeId<DesignInstanceId>(db.instances.resolve(token));
  found(db.chip().design().netlistStorage().contains(id), "instance not found");
  return id;
}

DesignNetId eccdb::c_api::netId(Db& db, uint64_t token)
{
  const auto id = nativeId<DesignNetId>(db.nets.resolve(token));
  found(db.chip().design().netlistStorage().contains(id), "net not found");
  return id;
}

namespace {

DesignInstanceTermId pinId(Db& db, eccdb_instance_id_t id, eccdb_str_view_t pin)
{
  const auto instance = instanceId(db, checkedCookie(db, id));
  const auto term = db.chip().design().netlistStorage().findInstanceTerm(instance, name(pin));
  found(bool(term), "pin not found");
  return term;
}

eccdb_status_t compactCount(const eccdb_db_t* key, uint64_t* out, RoutePrimitiveKind kind)
{
  return withDb(key, [&](Db& db) {
    const auto& routing = db.chip().design().routingStorage();
    uint64_t count = 0;
    for (const auto id : routing.wires()) {
      const auto& wire = routing.wire(id);
      for (uint32_t i = 0; i < wire.order.size(); ++i) {
        if (wireOrderKind(wire.order[i]) == kind && !wire.deleted(i))
          ++count;
      }
    }
    output(out) = count;
  });
}

}  // namespace

eccdb_status_t eccdb_die_bounds(const eccdb_db_t* key, eccdb_rect_t* out)
{
  return withDb(key, [&](Db& db) {
    if (db.partial) {
      const auto& bounds = db.partial->global.die_bbox;
      found(bounds.xl != bounds.xh || bounds.yl != bounds.yh, "die bounds are unavailable");
      output(out) = {bounds.xl, bounds.yl, bounds.xh, bounds.yh};
      return;
    }
    const auto& global = db.chip().design().globalStorage();
    found(global.hasDieArea(), "die bounds are unavailable");
    output(out) = rect(global.dieBounds());
  });
}

eccdb_status_t eccdb_core_bounds(const eccdb_db_t* key, eccdb_rect_t* out)
{
  return withDb(key, [&](Db& db) {
    if (db.partial) {
      const auto& bounds = db.partial->global.core_bbox;
      found(bounds.xl != bounds.xh || bounds.yl != bounds.yh, "core bounds are unavailable");
      output(out) = {bounds.xl, bounds.yl, bounds.xh, bounds.yh};
      return;
    }
    const auto& floorplan = db.chip().design().floorplanStorage();
    found(floorplan.hasCoreArea(), "core bounds are unavailable");
    output(out) = rect(floorplan.coreBounds());
  });
}

eccdb_status_t eccdb_row_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) { output(out) = db.chip().design().floorplanStorage().rowCount(); });
}

eccdb_status_t eccdb_row_at(const eccdb_db_t* key, uint32_t index, eccdb_row_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto& chip = db.chip();
    const auto& floorplan = chip.design().floorplanStorage();
    const auto id = floorplan.rows().at(index);
    const auto& row = floorplan.row(id);
    const auto& site = chip.library().siteStorage().site(row.site);
    output(out)
        = {view(row.name), view(site.name), point(row.origin), rect(floorplan.rowBounds(id)), static_cast<eccdb_orient_t>(row.orientation)};
  });
}

eccdb_status_t eccdb_instance_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) {
    output(out) = db.partial ? count32(db.partial->global.instance_count) : db.chip().design().netlistStorage().instanceCount();
  });
}

eccdb_status_t eccdb_find_instance(const eccdb_db_t* key, eccdb_str_view_t value, eccdb_instance_id_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto requested = name(value);
    if (const auto* netlist = db.partialNetlist()) {
      output(out) = {db.instances.publish(netlist->instance(requested)), db.cookie};
      return;
    }
    const auto id = db.chip().design().netlistStorage().findInstance(requested);
    found(bool(id), "instance not found");
    output(out) = {db.instances.publish(id.packed()), db.cookie};
  });
}

eccdb_status_t eccdb_get_instance(const eccdb_db_t* key, eccdb_instance_id_t id, eccdb_instance_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto native = instanceId(db, checkedCookie(db, id));
    const auto& instance = db.chip().design().netlistStorage().instance(native);
    output(out) = {id,
                   {instance.master.packed(), db.cookie},
                   view(instance.name),
                   point(instance.origin),
                   static_cast<eccdb_orient_t>(instance.orientation),
                   static_cast<eccdb_placement_status_t>(instance.placement_status)};
  });
}

eccdb_status_t eccdb_create_instance(eccdb_db_t* key, eccdb_str_view_t value, eccdb_master_id_t master, eccdb_instance_id_t* out)
{
  return withDb(key, [&](Db& db) {
    auto& result = output(out);
    auto& chip = db.chip();
    DesignInstance instance;
    instance.name = name(value);
    instance.master = masterId(db, master);
    require(!chip.design().netlistStorage().findInstance(instance.name), "instance name already exists", ECCDB_ERR_CONFLICT);
    const auto id = InstanceService(chip.context()).create(std::move(instance));
    ++db.revision;
    result = {db.instances.publish(id.packed()), db.cookie};
  });
}

eccdb_status_t eccdb_place_instance(eccdb_db_t* key, eccdb_instance_id_t id, eccdb_point_t origin, eccdb_orient_t orient,
                                    eccdb_placement_status_t status)
{
  return withDb(key, [&](Db& db) {
    const auto native = instanceId(db, checkedCookie(db, id));
    require(orient <= ECCDB_ORIENT_FW && status <= ECCDB_COVER, "invalid placement value");
    InstanceService(db.chip().context())
        .place(native, point(origin), static_cast<DesignOrientation>(orient), static_cast<DesignPlacementStatus>(status));
    ++db.revision;
  });
}

eccdb_status_t eccdb_destroy_instance(eccdb_db_t* key, eccdb_instance_id_t id)
{
  return withDb(key, [&](Db& db) {
    const auto native = instanceId(db, checkedCookie(db, id));
    found(InstanceService(db.chip().context()).destroy(native), "instance not found");
    db.instances.erase(id.raw);
    ++db.revision;
  });
}

eccdb_status_t eccdb_net_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) {
    output(out) = db.partial ? count32(db.partial->global.net_count) : db.chip().design().netlistStorage().netCount();
  });
}

eccdb_status_t eccdb_find_net(const eccdb_db_t* key, eccdb_str_view_t value, eccdb_net_id_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto requested = name(value);
    if (const auto* netlist = db.partialNetlist()) {
      output(out) = {db.nets.publish(netlist->net(requested)), db.cookie};
      return;
    }
    const auto id = db.chip().design().netlistStorage().findNet(requested);
    found(bool(id), "net not found");
    output(out) = {db.nets.publish(id.packed()), db.cookie};
  });
}

eccdb_status_t eccdb_create_net(eccdb_db_t* key, eccdb_str_view_t value, uint8_t special, eccdb_net_id_t* out)
{
  return withDb(key, [&](Db& db) {
    auto& result = output(out);
    auto& chip = db.chip();
    const auto& nets = chip.design().netlistStorage();
    const auto net_name = name(value);
    require(special <= 1, "invalid net kind");
    require(!(special ? nets.findSpecialNet(net_name) : nets.findRegularNet(net_name)), "net name already exists", ECCDB_ERR_CONFLICT);
    DesignNet net;
    net.name = net_name;
    const auto id = ConnectivityService(chip.context()).createNet(std::move(net), special != 0);
    ++db.revision;
    result = {db.nets.publish(id.packed()), db.cookie};
  });
}

eccdb_status_t eccdb_destroy_net(eccdb_db_t* key, eccdb_net_id_t id)
{
  return withDb(key, [&](Db& db) {
    const auto native = netId(db, checkedCookie(db, id));
    found(ConnectivityService(db.chip().context()).deleteNet(native), "net not found");
    db.nets.erase(id.raw);
    ++db.revision;
  });
}

eccdb_status_t eccdb_connect_pin(eccdb_db_t* key, eccdb_instance_id_t instance, eccdb_str_view_t pin, eccdb_net_id_t net)
{
  return withDb(key, [&](Db& db) {
    const auto native = netId(db, checkedCookie(db, net));
    ConnectivityService(db.chip().context()).connect(pinId(db, instance, pin), native);
    ++db.revision;
  });
}

eccdb_status_t eccdb_disconnect_pin(eccdb_db_t* key, eccdb_instance_id_t instance, eccdb_str_view_t pin)
{
  return withDb(key, [&](Db& db) {
    ConnectivityService(db.chip().context()).disconnect(pinId(db, instance, pin));
    ++db.revision;
  });
}

eccdb_status_t eccdb_block_term_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto* netlist = db.partialNetlist();
    output(out) = netlist ? netlist->block_terms : db.chip().design().netlistStorage().blockTermCount();
  });
}

eccdb_status_t eccdb_wire_count(const eccdb_db_t* key, uint64_t* out)
{
  return withDb(
      key, [&](Db& db) { output(out) = db.partial ? db.partial->global.wire_count : db.chip().design().routingStorage().wireCount(); });
}

eccdb_status_t eccdb_compact_segment_count(const eccdb_db_t* key, uint64_t* out)
{
  return compactCount(key, out, RoutePrimitiveKind::kSegment);
}

eccdb_status_t eccdb_compact_via_count(const eccdb_db_t* key, uint64_t* out)
{
  return compactCount(key, out, RoutePrimitiveKind::kVia);
}

eccdb_status_t eccdb_compact_patch_count(const eccdb_db_t* key, uint64_t* out)
{
  return compactCount(key, out, RoutePrimitiveKind::kPatch);
}
