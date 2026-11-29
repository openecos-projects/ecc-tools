// SPDX-License-Identifier: MulanPSL-2.0
#include "PlaceSession.h"

#include <stdexcept>
#include <utility>

#include "session/ChipSession.h"

namespace eccdb {

PlaceSession::PlaceSession(std::shared_ptr<ChipSession> db, PlaceOptions options) : _db(std::move(db)), _options(std::move(options))
{
  if (!_db)
    throw std::invalid_argument("PlaceSession needs a live database");
  _db->context().addObserver(*this);
}

PlaceSession::~PlaceSession()
{
  _db->context().removeObserver(*this);
}

void PlaceSession::afterChange(const DatabaseChange& change) noexcept
{
  using D = DatabaseChangeDomain;
  if (includes(change.domains, D::kInstances | D::kConnectivity | D::kFloorplan | D::kGeometry | D::kRouting))
    _physical_dirty.store(true);
  if (includes(change.domains, D::kConnectivity | D::kFloorplan | D::kConstraints))
    _topology_dirty.store(true);
}

std::shared_ptr<PlaceTable> PlaceSession::physicalTable(bool fresh)
{
  std::lock_guard lock(_mutex);
  if (fresh)
    _physical_dirty.store(true);
  return physicalTableLocked();
}

std::shared_ptr<PlaceTable> PlaceSession::physicalTableLocked()
{
  const auto guard = _db->context().freezeReads();
  if (_physical_dirty.load()) {
    auto next = buildPhysical();
    if (_options.with_routability)
      buildRoutability(*next);
    _physical = std::move(next);
    _physical_dirty.store(false);
  }
  return _physical;
}

}  // namespace eccdb
