// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"
#include "eccdb_geometry.h"
#include "instance/InstanceService.h"

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

struct Edit
{
  std::shared_ptr<Db> db;
  uint64_t revision;
  std::vector<eccdb_delta_event_t> moves;
  std::unordered_map<uint64_t, std::size_t> by_instance;
  bool open = true;
};

using Edits = Handles<eccdb_edit_session_t, Edit>;

template <class Action>
eccdb_status_t withEdit(eccdb_edit_session_t* key, Action action)
{
  return guarded([&] {
    auto edit = Edits::get(key);
    std::lock_guard lock(edit->db->mutex);
    require(edit->open, "edit session is closed", ECCDB_ERR_INVALID_DB_HANDLE);
    edit->db->checkAccess();
    action(*edit);
  });
}

void finish(eccdb_edit_session_t* key, Edit& edit)
{
  edit.open = false;
  std::erase(edit.db->edits, key);
  Edits::erase(key);
}

bool matches(const Edit& edit)
{
  return edit.db->revision == edit.revision && !edit.db->transaction;
}

}  // namespace

void eccdb::c_api::closeEdits(Db& db)
{
  for (auto* key : db.edits)
    Edits::erase(key);
  db.edits.clear();
}

eccdb_status_t eccdb_edit_session_begin(eccdb_db_t* key, uint64_t revision, eccdb_edit_session_t** out)
{
  if (out)
    *out = nullptr;
  return withDb(key, [&](Db& db) {
    output(out);
    require(revision == db.revision && !db.transaction, "edit revision conflict", ECCDB_ERR_CONFLICT);
    auto edit = std::make_shared<Edit>();
    edit->db = Databases::get(key);
    edit->revision = revision;
    db.edits.reserve(db.edits.size() + 1);
    *out = Edits::insert(std::move(edit));
    db.edits.push_back(*out);
  });
}

eccdb_status_t eccdb_edit_move_instance(eccdb_edit_session_t* key, eccdb_instance_id_t id, int32_t dx, int32_t dy)
{
  return withEdit(key, [&](Edit& edit) {
    require(matches(edit), "edit revision conflict", ECCDB_ERR_CONFLICT);
    auto& db = *edit.db;
    const auto native = instanceId(db, checkedCookie(db, id));
    const auto origin = point(db.chip().design().netlistStorage().instance(native).origin);
    const auto at = edit.by_instance.find(id.raw);
    const auto prior = at == edit.by_instance.end() ? origin : edit.moves[at->second].after;
    const auto x = int64_t{prior.x} + dx;
    const auto y = int64_t{prior.y} + dy;
    require(std::in_range<int32_t>(x) && std::in_range<int32_t>(y), "instance translation exceeds the DBU range");
    const eccdb_point_t after{static_cast<int32_t>(x), static_cast<int32_t>(y)};
    if (at == edit.by_instance.end()) {
      edit.moves.push_back({id, origin, after, ECCDB_DELTA_INSTANCE_MOVED});
      try {
        edit.by_instance.emplace(id.raw, edit.moves.size() - 1);
      } catch (...) {
        edit.moves.pop_back();
        throw;
      }
    } else {
      edit.moves[at->second].after = after;
    }
  });
}

eccdb_status_t eccdb_edit_session_commit(eccdb_edit_session_t* key, uint32_t* count, const eccdb_delta_event_t** deltas)
{
  return withEdit(key, [&](Edit& edit) {
    output(count) = 0;
    output(deltas) = nullptr;
    require(matches(edit), "edit revision conflict", ECCDB_ERR_CONFLICT);
    const auto size = count32(edit.moves.size());
    if (size) {
      auto& db = *edit.db;
      auto result = std::make_unique<eccdb_delta_event_t[]>(size);
      std::copy(edit.moves.begin(), edit.moves.end(), result.get());
      auto& chip = db.chip();
      std::vector<InstancePlacement> placements;
      placements.reserve(size);
      for (const auto& move : edit.moves) {
        const auto native = instanceId(db, move.instance.raw);
        const auto& before = chip.design().netlistStorage().instance(native);
        placements.push_back({native, point(move.after), before.orientation, before.placement_status});
      }
      InstanceService(chip.context()).placeBatch(placements);
      ++db.revision;
      *deltas = result.release();
    }
    *count = size;
    finish(key, edit);
  });
}

eccdb_status_t eccdb_edit_session_abort(eccdb_edit_session_t* key)
{
  return withEdit(key, [&](Edit& edit) { finish(key, edit); });
}

void eccdb_delta_events_release(const eccdb_delta_event_t* deltas)
{
  delete[] deltas;
}
