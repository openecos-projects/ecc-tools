// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "context/DatabaseContext.h"

#include <algorithm>
#include <boost/container/small_vector.hpp>

#include "design/DesignStore.h"

namespace eccdb {

DatabaseContext::DatabaseContext(DesignStore& design, TechStore* technology, LibraryStore* library) noexcept
    : _design(&design), _technology(technology), _library(library)
{
}

DatabaseContext::DatabaseContext(TechStore& technology, LibraryStore& library, DesignStore& design) noexcept
    : DatabaseContext(design, &technology, &library)
{
}

DatabaseContext::ReadFreezeGuard::ReadFreezeGuard(const DatabaseContext& context) : ReadFreezeGuard(context.design())
{
}

DatabaseContext::ReadFreezeGuard::ReadFreezeGuard(const DesignStore& design) : _guard(design.freezeReads())
{
}

DesignAccess::WriteGuard DatabaseContext::writeGuard() const
{
  {
    std::lock_guard lock(_observer_mutex);
    if (_notification_depth != 0)
      throw std::logic_error("database mutation during notification");
  }
  return _design->writeGuard();
}

void DatabaseContext::addObserver(DatabaseObserver& observer)
{
  std::lock_guard lock(_observer_mutex);
  if (std::find(_observers.begin(), _observers.end(), &observer) == _observers.end()) {
    _observers.push_back(&observer);
  }
}

void DatabaseContext::removeObserver(DatabaseObserver& observer) noexcept
{
  std::lock_guard lock(_observer_mutex);
  std::erase(_observers, &observer);
}

void DatabaseContext::notifyBefore(const DatabaseChange& change) noexcept
{
  notify(change, true);
}

void DatabaseContext::notifyAfter(const DatabaseChange& change) noexcept
{
  notify(change, false);
}

void DatabaseContext::notify(const DatabaseChange& change, bool before) noexcept
{
  std::lock_guard lock(_observer_mutex);
  if (_notification_depth != 0)
    return;
  const boost::container::small_vector<DatabaseObserver*, 8> observers(_observers.begin(), _observers.end());
  ++_notification_depth;
  if (!before)
    ++_revision;
  for (auto* observer : observers) {
    // A callback can remove a later observer and release its lifetime.
    if (std::find(_observers.begin(), _observers.end(), observer) == _observers.end())
      continue;
    if (before)
      observer->beforeChange(change);
    else
      observer->afterChange(change);
  }
  --_notification_depth;
}

}  // namespace eccdb
