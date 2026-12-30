// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "context/DatabaseContext.h"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <utility>

#include "design/DesignStore.h"

namespace eccdb {
namespace {

struct NotificationScope;
thread_local NotificationScope* active_notifying_head = nullptr;

struct NotificationScope
{
  explicit NotificationScope(const DatabaseContext& context) noexcept : context(context), previous(active_notifying_head)
  {
    active_notifying_head = this;
  }

  ~NotificationScope() { active_notifying_head = previous; }
  NotificationScope(const NotificationScope&) = delete;
  NotificationScope& operator=(const NotificationScope&) = delete;

  const DatabaseContext& context;
  NotificationScope* const previous;
};

bool isThreadNotifying(const DatabaseContext& context) noexcept
{
  for (auto* scope = active_notifying_head; scope != nullptr; scope = scope->previous) {
    if (&scope->context == &context)
      return true;
  }
  return false;
}

}  // namespace

thread_local DatabaseContext::DeferredNotificationGuard* DatabaseContext::_active_deferred_head = nullptr;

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

DatabaseContext::WriteGuard::WriteGuard(const DatabaseContext& context)
{
  for (;;) {
    std::unique_lock observer_lock(context._observer_mutex);
    if (isThreadNotifying(context))
      throw std::logic_error("database mutation during notification");
    if (auto design_guard = context.design().tryWriteGuard()) {
      _observer_lock = std::move(observer_lock);
      _design_guard = std::move(*design_guard);
      return;
    }
    // Release the observer mutex so the current design writer can enter a service write.
    observer_lock.unlock();
    context.design().waitForWriteTurn();
  }
}

DatabaseContext::DeferredNotificationGuard::DeferredNotificationGuard(DatabaseContext& context) noexcept : _context(context)
{
  _previous = _active_deferred_head;
  _active_deferred_head = this;
}

DatabaseContext::DeferredNotificationGuard::~DeferredNotificationGuard() noexcept
{
  auto** link = &_active_deferred_head;
  while (*link != this)
    link = &(*link)->_previous;
  *link = _previous;
}

bool DatabaseContext::isThreadDeferred(const DatabaseContext& context) noexcept
{
  for (auto* guard = _active_deferred_head; guard != nullptr; guard = guard->_previous) {
    if (&guard->_context == &context)
      return true;
  }
  return false;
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
  if (isThreadNotifying(*this)) {
    // Preserve all indices until the active notification has finished.
    std::replace(_observers.begin(), _observers.end(), &observer, static_cast<DatabaseObserver*>(nullptr));
    return;
  }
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
  if ((isThreadDeferred(*this) && change.geometry_deletions.empty()) || isThreadNotifying(*this))
    return;
  std::lock_guard lock(_observer_mutex);
  const NotificationScope notifying{*this};
  // Callbacks can release another observer or reallocate the vector by
  // registering more observers. New subscriptions start at the next event.
  const auto count = _observers.size();
  if (!before)
    ++_revision;
  for (std::size_t i = 0; i < count; ++i) {
    auto* observer = _observers[i];
    if (observer == nullptr)
      continue;
    if (before)
      observer->beforeChange(change);
    else
      observer->afterChange(change);
  }
  std::erase(_observers, nullptr);
}

}  // namespace eccdb
