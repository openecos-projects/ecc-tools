// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

#include "design/DesignAccess.h"
#include "design/DesignIds.h"
#include "design/routing/component/ShapeHandle.h"
#include "design/GeometryOwner.h"

namespace eccdb {

struct DatabaseContextBatchTestAccess;
class DesignStore;
class LibraryStore;
class PlaceSession;
class TechStore;

enum class DatabaseChangeDomain : uint32_t
{
  kNone = 0,
  kInstances = 1u << 0,
  kConnectivity = 1u << 1,
  kGeometry = 1u << 2,
  kRouting = 1u << 3,
  kFloorplan = 1u << 4,
  kConstraints = 1u << 5,
  kPinAccess = 1u << 6,
  kAntenna = 1u << 7,
};

[[nodiscard]] constexpr DatabaseChangeDomain operator|(DatabaseChangeDomain lhs, DatabaseChangeDomain rhs) noexcept
{
  return static_cast<DatabaseChangeDomain>(static_cast<uint32_t>(lhs) | static_cast<uint32_t>(rhs));
}

[[nodiscard]] constexpr bool includes(DatabaseChangeDomain value, DatabaseChangeDomain domain) noexcept
{
  return (static_cast<uint32_t>(value) & static_cast<uint32_t>(domain)) != 0;
}

// Synchronous notifications borrow their ID arrays for the callback duration.
// Deleted IDs describe the change; only beforeChange may inspect old objects.
struct DatabaseChange
{
  DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;
  std::span<const DesignInstanceId> instances;
  std::span<const DesignNetId> nets;
  std::span<const DesignRouteShapeId> shapes;
  // Canonical children replaced under surviving owners. Detached journals
  // must not restore old children into the new collection.
  std::span<const GeometryOwner> geometry_replacements;
  // Permanent child deletions, distinct from reversible session removal.
  // beforeChange may capture the live owner/ordinal; afterChange commits it.
  std::span<const DesignRouteShapeId> geometry_deletions;
};

class DatabaseObserver
{
 public:
  virtual ~DatabaseObserver() = default;
  virtual void beforeChange(const DatabaseChange&) noexcept {}
  virtual void afterChange(const DatabaseChange&) noexcept {}
};

// Stores and observers are borrowed and must outlive their use.
// Callbacks may edit subscriptions and must keep registered observers alive.
// Optional Tech/Library stores support design-only native tools and fixtures.
class DatabaseContext
{
 public:
  explicit DatabaseContext(DesignStore& design, TechStore* technology = nullptr, LibraryStore* library = nullptr) noexcept;
  DatabaseContext(TechStore& technology, LibraryStore& library, DesignStore& design) noexcept;
  DatabaseContext(const DatabaseContext&) = delete;
  DatabaseContext& operator=(const DatabaseContext&) = delete;

  [[nodiscard]] DesignStore& design() const noexcept { return *_design; }
  [[nodiscard]] TechStore* technology() const noexcept { return _technology; }
  [[nodiscard]] LibraryStore* library() const noexcept { return _library; }
  [[nodiscard]] uint64_t revision() const noexcept { return _revision.load(std::memory_order_relaxed); }
  class WriteGuard
  {
   public:
    explicit WriteGuard(const DatabaseContext& context);
    explicit WriteGuard(const DatabaseContext&&) = delete;
    WriteGuard(const WriteGuard&) = delete;
    WriteGuard& operator=(const WriteGuard&) = delete;
    WriteGuard(WriteGuard&&) = delete;
    WriteGuard& operator=(WriteGuard&&) = delete;

   private:
    // Release design access before the observer lock.
    std::unique_lock<std::recursive_mutex> _observer_lock;
    DesignAccess::WriteGuard _design_guard;
  };

  // The context must outlive the returned WriteGuard.
  [[nodiscard]] WriteGuard writeGuard() const& { return WriteGuard{*this}; }
  WriteGuard writeGuard() const&& = delete;

  class ReadFreezeGuard
  {
   public:
    explicit ReadFreezeGuard(const DatabaseContext& context);
    explicit ReadFreezeGuard(const DesignStore& design);

   private:
    DesignAccess::ReadFreezeGuard _guard;
  };

  [[nodiscard]] ReadFreezeGuard freezeReads() const { return ReadFreezeGuard{*this}; }

  void addObserver(DatabaseObserver& observer);
  void removeObserver(DatabaseObserver& observer) noexcept;
  void notifyBefore(const DatabaseChange& change) noexcept;
  void notifyAfter(const DatabaseChange& change) noexcept;

 private:
  friend class PlaceSession;
  friend struct DatabaseContextBatchTestAccess;

  class DeferredNotificationGuard
  {
   public:
    ~DeferredNotificationGuard() noexcept;
    DeferredNotificationGuard(const DeferredNotificationGuard&) = delete;
    DeferredNotificationGuard& operator=(const DeferredNotificationGuard&) = delete;
    DeferredNotificationGuard(DeferredNotificationGuard&&) = delete;
    DeferredNotificationGuard& operator=(DeferredNotificationGuard&&) = delete;

   private:
    friend class DatabaseContext;
    explicit DeferredNotificationGuard(DatabaseContext& context) noexcept;

    DatabaseContext& _context;
    DeferredNotificationGuard* _previous = nullptr;
  };

  // Defer only edits whose beforeChange events can be discarded. Permanent geometry
  // deletion events still run immediately so observers can capture live ordinals.
  // Hold writeGuard() throughout deferral, any rollback, and publication on the
  // creating thread. End deferral before publishing the batch with notifyAfter().
  [[nodiscard]] DeferredNotificationGuard deferNotifications() & noexcept { return DeferredNotificationGuard{*this}; }

  static thread_local DeferredNotificationGuard* _active_deferred_head;
  static bool isThreadDeferred(const DatabaseContext& context) noexcept;
  void notify(const DatabaseChange& change, bool before) noexcept;

  DesignStore* _design;
  TechStore* _technology;
  LibraryStore* _library;
  std::atomic<uint64_t> _revision{1};
  mutable std::recursive_mutex _observer_mutex;
  std::vector<DatabaseObserver*> _observers;
};

using ReadFreezeGuard = DatabaseContext::ReadFreezeGuard;

}  // namespace eccdb
