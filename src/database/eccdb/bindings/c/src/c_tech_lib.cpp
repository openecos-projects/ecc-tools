// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"
#include "eccdb_tech_lib.h"

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

eccdb_tech_layer_info_t layerInfo(Db& db, TechLayerId id)
{
  found(bool(id), "layer not found");
  const auto& tech = db.chip().technology();
  const auto& layer = tech.layerInfo(id);
  const auto& registry = tech.techRegistry().registry();
  eccdb_tech_layer_info_t info{
      {id.packed(), db.cookie}, view(layer.name), *tech.layerPosition(id), layer.flags, ECCDB_LAYER_OVERLAP, 0, 0, 0, 0};
  if (const auto* routing = registry.try_get<TechRoutingLayer>(id.entity())) {
    info.kind = ECCDB_LAYER_ROUTING;
    info.direction = static_cast<uint8_t>(routing->direction);
    info.width = routing->width;
    info.pitch_x = routing->pitch_x;
    info.pitch_y = routing->pitch_y;
  } else if (registry.all_of<TechCutLayer>(id.entity())) {
    info.kind = ECCDB_LAYER_CUT;
  } else if (registry.all_of<TechImplantLayer>(id.entity())) {
    info.kind = ECCDB_LAYER_IMPLANT;
  } else if (registry.all_of<TechMastersliceLayer>(id.entity())) {
    info.kind = ECCDB_LAYER_MASTERSLICE;
  }
  return info;
}

eccdb_tech_layer_info_t layerInfo(const Db& db, const FirstFrame::Layer& layer)
{
  const auto& row = layer.record;
  return {{row.id, db.cookie}, view(layer.name), row.order, row.flags, row.type, row.dir, row.width, row.pitch_x, row.pitch_y};
}

eccdb_cell_master_info_t masterInfo(Db& db, LibraryCellMasterId id)
{
  found(bool(id), "cell master not found");
  const auto& master = db.chip().library().cellMasterStorage().cellMaster(id);
  return {{id.packed(), db.cookie},         view(master.name), master.width, master.height, master.origin_x, master.origin_y,
          static_cast<uint8_t>(master.type)};
}

}  // namespace

void eccdb::c_api::validateLayer(Db& db, eccdb_layer_id_t id)
{
  const auto native = nativeId<TechLayerId>(checkedCookie(db, id));
  if (const auto* frame = db.firstFrame()) {
    found(std::ranges::any_of(frame->layers, [&](const auto& layer) { return layer.record.id == id.raw; }), "layer not found");
    return;
  }
  found(db.chip().technology().contains(native), "layer not found");
}

LibraryCellMasterId eccdb::c_api::masterId(Db& db, eccdb_master_id_t id)
{
  const auto native = nativeId<LibraryCellMasterId>(checkedCookie(db, id));
  found(db.chip().library().cellMasterStorage().contains(native), "cell master not found");
  return native;
}

eccdb_status_t eccdb_tech_layer_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto* frame = db.firstFrame();
    output(out) = count32(frame ? frame->layers.size() : db.chip().technology().layerSequence().size());
  });
}

eccdb_status_t eccdb_tech_layer_at(const eccdb_db_t* key, uint32_t index, eccdb_tech_layer_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto* frame = db.firstFrame();
    output(out) = frame ? layerInfo(db, frame->layers.at(index)) : layerInfo(db, db.chip().technology().layerSequence().at(index));
  });
}

eccdb_status_t eccdb_tech_layer_by_name(const eccdb_db_t* key, eccdb_str_view_t layer, eccdb_tech_layer_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto requested = name(layer);
    if (const auto* frame = db.firstFrame()) {
      const auto row = std::ranges::find(frame->layers, requested, &FirstFrame::Layer::name);
      found(row != frame->layers.end(), "layer not found");
      output(out) = layerInfo(db, *row);
      return;
    }
    output(out) = layerInfo(db, db.chip().technology().findLayer(requested));
  });
}

eccdb_status_t eccdb_tech_via_master_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) { output(out) = count32(db.chip().technology().viaMasterStorage().viaMasters().size()); });
}

eccdb_status_t eccdb_tech_via_master_at(const eccdb_db_t* key, uint32_t index, eccdb_via_master_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto& storage = db.chip().technology().viaMasterStorage();
    const auto id = storage.viaMasters().at(index);
    const auto& via = storage.viaMaster(id);
    output(out) = {{id.packed(), db.cookie}, view(via.name), rect(storage.geometry(id).bounding_box),
                   via.resistance,           via.flags,      static_cast<uint8_t>(storage.hasGeneratedViaMaster(id))};
  });
}

eccdb_status_t eccdb_lib_site_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) { output(out) = count32(db.chip().library().siteStorage().siteCount()); });
}

eccdb_status_t eccdb_lib_site_at(const eccdb_db_t* key, uint32_t index, eccdb_site_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto& sites = db.chip().library().siteStorage();
    const auto& site = sites.site(sites.sites().at(index));
    output(out) = {view(site.name), site.width, site.height, static_cast<uint8_t>(site.site_class)};
  });
}

eccdb_status_t eccdb_lib_cell_master_count(const eccdb_db_t* key, uint32_t* out)
{
  return withDb(key, [&](Db& db) { output(out) = count32(db.chip().library().cellMasterStorage().cellMasterCount()); });
}

eccdb_status_t eccdb_lib_cell_master_at(const eccdb_db_t* key, uint32_t index, eccdb_cell_master_info_t* out)
{
  return withDb(key, [&](Db& db) { output(out) = masterInfo(db, db.chip().library().cellMasterStorage().cellMasters().at(index)); });
}

eccdb_status_t eccdb_lib_cell_master_by_name(const eccdb_db_t* key, eccdb_str_view_t master, eccdb_cell_master_info_t* out)
{
  return withDb(key, [&](Db& db) { output(out) = masterInfo(db, db.chip().library().cellMasterStorage().findCellMaster(name(master))); });
}

eccdb_status_t eccdb_lib_master_term_count(const eccdb_db_t* key, eccdb_master_id_t master, uint32_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto& lib = db.chip().library();
    output(out) = count32(lib.cellMasterStorage().cellMaster(masterId(db, master)).terms.size());
  });
}

eccdb_status_t eccdb_lib_master_term_at(const eccdb_db_t* key, eccdb_master_id_t master, uint32_t index, eccdb_master_term_info_t* out)
{
  return withDb(key, [&](Db& db) {
    const auto& lib = db.chip().library();
    const auto id = lib.cellMasterStorage().cellMaster(masterId(db, master)).terms.at(index);
    const auto& term = lib.masterTermStorage().masterTerm(id);
    output(out) = {view(term.name), count32(term.ports.size()), static_cast<uint8_t>(term.direction), static_cast<uint8_t>(term.use),
                   static_cast<uint8_t>(term.shape)};
  });
}
