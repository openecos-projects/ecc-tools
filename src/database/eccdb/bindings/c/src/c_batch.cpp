// SPDX-License-Identifier: MulanPSL-2.0

#include "c_batches.h"
#include "instance/InstanceService.h"

using namespace eccdb;
using namespace eccdb::c_api;

eccdb_placement_arrays_view_t Placement::view() const
{
  return {ids.data(), x.data(), y.data(), width.data(), height.data(), orient.data(), status.data(), count32(ids.size()), cookie, revision};
}

namespace {

void fillPlacement(Db& db, Placement& data, Instances* instances = nullptr)
{
  auto& chip = db.chip();
  const auto& netlist = chip.design().netlistStorage();
  const auto& masters = chip.library().cellMasterStorage();
  data.cookie = db.cookie;
  data.revision = db.revision;
  const auto count = netlist.instanceCount();
  data.ids.reserve(count);
  data.x.reserve(count);
  data.y.reserve(count);
  data.width.reserve(count);
  data.height.reserve(count);
  data.orient.reserve(count);
  data.status.reserve(count);
  if (instances) {
    instances->master.reserve(count);
    instances->offsets.reserve(std::size_t{count} + 1);
  }
  netlist.forEachInstance([&](DesignInstanceId id, const DesignInstance& value, auto) {
    const auto& master = masters.cellMaster(value.master);
    const auto turn = isQuarterTurnOrientation(value.orientation);
    const auto width = turn ? master.height : master.width;
    const auto height = turn ? master.width : master.height;
    require(width <= INT32_MAX && height <= INT32_MAX, "master size exceeds placement column range", ECCDB_ERR_INTERNAL);
    data.ids.push_back(db.instances.publish(id.packed()));
    data.x.push_back(value.origin.x);
    data.y.push_back(value.origin.y);
    data.width.push_back(static_cast<int32_t>(width));
    data.height.push_back(static_cast<int32_t>(height));
    data.orient.push_back(static_cast<uint8_t>(value.orientation));
    data.status.push_back(static_cast<uint8_t>(value.placement_status));
    if (instances) {
      require(value.name.size() <= INT32_MAX - instances->names.size(), "batch name arena is too large", ECCDB_ERR_INTERNAL);
      instances->master.push_back(value.master.packed());
      instances->names += value.name;
      instances->offsets.push_back(static_cast<int32_t>(instances->names.size()));
    }
  });
}

}  // namespace

eccdb_status_t eccdb_export_placement_batch(const eccdb_db_t* key, eccdb_placement_batch_t** out, eccdb_placement_arrays_view_t* view)
{
  if (out)
    *out = nullptr;
  return withDb(key, [&](Db& db) {
    output(out);
    output(view) = {};
    auto batch = std::make_unique<eccdb_placement_batch>();
    batch->data = std::make_shared<Placement>();
    fillPlacement(db, *batch->data);
    *view = batch->data->view();
    *out = batch.release();
  });
}

void eccdb_placement_batch_release(eccdb_placement_batch_t* batch)
{
  delete batch;
}

eccdb_status_t eccdb_export_instance_view_batch(const eccdb_db_t* key, eccdb_instance_view_batch_t** out, eccdb_instance_view_t* view)
{
  if (out)
    *out = nullptr;
  return withDb(key, [&](Db& db) {
    output(out);
    output(view) = {};
    auto batch = std::make_unique<eccdb_instance_view_batch>();
    batch->data = std::make_shared<Instances>();
    auto& data = *batch->data;
    fillPlacement(db, data.placement, &data);
    *view = {data.placement.view(), data.master.data(), data.offsets.data(), data.names.data()};
    *out = batch.release();
  });
}

void eccdb_instance_view_batch_release(eccdb_instance_view_batch_t* batch)
{
  delete batch;
}

eccdb_status_t eccdb_apply_placement_batch(eccdb_db_t* key, uint32_t count, const uint64_t* ids, const int32_t* x, const int32_t* y,
                                           const uint8_t* orient)
{
  return withDb(key, [&](Db& db) {
    if (!count)
      return;
    require(ids && x && y, "placement input column is null");
    std::vector<InstancePlacement> edits;
    edits.reserve(count);
    auto& chip = db.chip();
    for (uint32_t i = 0; i < count; ++i) {
      const auto id = instanceId(db, ids[i]);
      const auto& before = chip.design().netlistStorage().instance(id);
      require(!orient || orient[i] <= ECCDB_ORIENT_FW, "invalid orientation");
      edits.push_back({id, {x[i], y[i]}, orient ? static_cast<DesignOrientation>(orient[i]) : before.orientation, before.placement_status});
    }
    InstanceService(chip.context()).placeBatch(edits);
    ++db.revision;
  });
}
