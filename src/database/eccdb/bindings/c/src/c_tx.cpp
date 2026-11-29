// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"

using namespace eccdb;
using namespace eccdb::c_api;

uint64_t IdCatalog::publish(uint64_t native_id)
{
  const auto found = by_native.find(native_id);
  if (found != by_native.end())
    return found->second;
  const auto token = nextToken();
  by_token.emplace(token, native_id);
  try {
    by_native.emplace(native_id, token);
  } catch (...) {
    by_token.erase(token);
    throw;
  }
  return token;
}

uint64_t IdCatalog::resolve(uint64_t token) const
{
  const auto it = by_token.find(token);
  found(it != by_token.end(), "unknown or retired object ID");
  return it->second;
}

void IdCatalog::erase(uint64_t token)
{
  by_native.erase(by_token.at(token));
  by_token.erase(token);
}

Snapshot Db::snapshot()
{
  return {binary_v3::BinaryV3Archive::clone(chip()), instances, nets};
}

void Db::restore(Snapshot&& saved)
{
  session = std::move(saved.chip);
  instances = std::move(saved.instances);
  nets = std::move(saved.nets);
}

namespace {

eccdb_status_t finishTransaction(eccdb_tx_t* tx, bool rollback)
{
  return guarded([&] {
    auto db = Transactions::get(tx);
    std::lock_guard lock(db->mutex);
    db->checkAccess();
    require(db->transaction == tx, "transaction is closed", ECCDB_ERR_INVALID_DB_HANDLE);
    if (rollback) {
      db->restore(std::move(*db->rollback));
      ++db->revision;
    }
    db->rollback.reset();
    db->transaction = nullptr;
    Transactions::erase(tx);
  });
}

}  // namespace

eccdb_status_t eccdb_tx_begin(eccdb_db_t* key, eccdb_tx_t** out)
{
  if (out)
    *out = nullptr;
  return withDb(key, [&](Db& db) {
    output(out);
    require(!db.transaction, "transaction already active", ECCDB_ERR_CONFLICT);
    auto saved = db.snapshot();
    auto* tx = Transactions::insert(Databases::get(key));
    db.rollback.emplace(std::move(saved));
    db.owner = std::this_thread::get_id();
    db.transaction = tx;
    *out = tx;
  });
}

eccdb_status_t eccdb_tx_commit(eccdb_tx_t* tx)
{
  return finishTransaction(tx, false);
}

eccdb_status_t eccdb_tx_rollback(eccdb_tx_t* tx)
{
  return finishTransaction(tx, true);
}
