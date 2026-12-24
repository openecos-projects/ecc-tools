// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <latch>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "DesignTestFixture.h"
#include "connectivity/ConnectivityService.h"
#include "context/DatabaseContext.h"
#include "design/GeometryOwner.h"
#include "index/SpatialQuery.h"
#include "instance/InstanceService.h"

namespace eccdb {

struct DatabaseContextBatchTestAccess
{
  [[nodiscard]] static auto deferNotifications(DatabaseContext& context) noexcept { return context.deferNotifications(); }
};

namespace {

template <typename Context>
concept CanCreateWriteGuard = requires
{
  std::declval<Context>().writeGuard();
};

static_assert(!std::is_constructible_v<DatabaseContext::WriteGuard, DatabaseContext&&>);
static_assert(!CanCreateWriteGuard<DatabaseContext>);

struct ChangeObserver final : DatabaseObserver
{
  void beforeChange(const DatabaseChange&) noexcept override { ++before_count; }

  void afterChange(const DatabaseChange& change) noexcept override
  {
    ++after_count;
    last_domains = change.domains;
  }

  uint32_t before_count = 0;
  uint32_t after_count = 0;
  DatabaseChangeDomain last_domains = DatabaseChangeDomain::kNone;
};

// Reads and business edits operate on the same native model.
TEST_F(DesignStorageTest, NativeStorageReadsServiceManagedConnectivityAndLifecycle)
{
  DatabaseContext context{design};
  ChangeObserver observer;
  context.addObserver(observer);
  ConnectivityService connectivity(context);
  InstanceService instances(context);
  auto& netlist = design.netlistStorage();

  const auto signal = connectivity.createNet(DesignNet{.name = "signal", .use = DesignSignalUse::kSignal});
  const auto power = connectivity.createNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower}, true);
  const auto instance = instances.create(createInstance("u1", {10, 20}));
  const auto input = netlist.findInstanceTerm(instance, "A");
  const auto block = connectivity.createBlockTerm(
      DesignBlockTerm{.name = "IN", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kSignal});

  ASSERT_TRUE(signal);
  ASSERT_TRUE(power);
  ASSERT_TRUE(instance);
  ASSERT_TRUE(input);
  ASSERT_TRUE(block);
  EXPECT_TRUE(netlist.contains(signal));
  EXPECT_TRUE(netlist.isSpecialNet(power));
  EXPECT_EQ(netlist.net(signal).name, "signal");
  EXPECT_EQ(netlist.findInstance("u1"), instance);

  connectivity.connect(input, signal);
  connectivity.connect(block, signal);
  EXPECT_EQ(netlist.instanceTerm(input).net, signal);
  EXPECT_EQ(netlist.blockTerm(block).net, signal);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), input);
  EXPECT_EQ(netlist.blockTerms(signal).front(), block);

  auto net = netlist.net(signal);
  net.name = "signal_main";
  net.source = DesignNetSource::kUser;
  net.flags |= DesignNetFlag::kHasWeight;
  net.weight = 5;
  connectivity.setNetProperties(signal, std::move(net));
  instances.place(instance, {100, 200}, DesignOrientation::kN, DesignPlacementStatus::kFixed);

  EXPECT_FALSE(netlist.findNet("signal"));
  EXPECT_EQ(netlist.findNet("signal_main"), signal);
  EXPECT_EQ(netlist.net(signal).weight, 5);
  EXPECT_EQ(netlist.instance(instance).origin, (Point{100, 200}));
  EXPECT_EQ(netlist.instance(instance).placement_status, DesignPlacementStatus::kFixed);

  connectivity.disconnect(input, signal);
  connectivity.disconnect(block, signal);
  EXPECT_FALSE(netlist.instanceTerm(input).net);
  EXPECT_FALSE(netlist.blockTerm(block).net);
  EXPECT_TRUE(connectivity.deleteBlockTerm(block));
  EXPECT_TRUE(instances.destroy(instance));
  EXPECT_TRUE(connectivity.deleteNet(signal));
  EXPECT_FALSE(netlist.contains(signal));
  EXPECT_FALSE(netlist.contains(instance));
  EXPECT_FALSE(netlist.contains(block));
  EXPECT_GT(observer.after_count, 0u);
  EXPECT_EQ(context.revision(), static_cast<uint64_t>(observer.after_count) + 1u);
  EXPECT_TRUE(includes(observer.last_domains, DatabaseChangeDomain::kConnectivity));
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, FailedServiceMutationDoesNotNotifyOrAdvanceContextRevision)
{
  DatabaseContext context{design};
  ChangeObserver observer;
  context.addObserver(observer);
  ConnectivityService connectivity(context);
  const auto signal = connectivity.createNet(DesignNet{.name = "signal"});
  const auto revision_after_create = context.revision();
  const auto notifications_after_create = observer.after_count;

  EXPECT_THROW(connectivity.renameNet(DesignNetId{}, "missing"), std::invalid_argument);
  EXPECT_EQ(context.revision(), revision_after_create);
  EXPECT_EQ(observer.after_count, notifications_after_create);

  connectivity.renameNet(signal, "signal_eco");
  EXPECT_EQ(context.revision(), revision_after_create + 1u);
  EXPECT_EQ(observer.after_count, notifications_after_create + 1u);
  EXPECT_EQ(design.netlistStorage().findNet("signal_eco"), signal);
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, BeforeOnlyObserverKeepsTheGeometryIdentityOfARetiredInstance)
{
  struct BeforeOnly final : DatabaseObserver
  {
    void beforeChange(const DatabaseChange& change) noexcept override
    {
      ASSERT_EQ(change.instances.size(), 1u);
      EXPECT_TRUE(includes(change.domains, DatabaseChangeDomain::kGeometry));
      removed = GeometryOwner::from(GeometryOwnerDomain::kDesignInstance, change.instances.front());
    }
    GeometryOwner removed;
  } observer;
  DatabaseContext context{design};
  InstanceService instances(context);
  context.addObserver(observer);
  const auto original = instances.create(createInstance("original"));
  EXPECT_FALSE(observer.removed.valid());
  const auto revision = context.revision();
  EXPECT_TRUE(instances.destroy(original));
  context.removeObserver(observer);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_FALSE(design.netlistStorage().contains(original));
  EXPECT_TRUE(observer.removed.valid());
  EXPECT_EQ(observer.removed.value, original.packed());
  EXPECT_EQ(observer.removed.domain, GeometryOwnerDomain::kDesignInstance);
  const auto replacement = instances.create(createInstance("original"));
  EXPECT_NE(observer.removed, GeometryOwner::from(GeometryOwnerDomain::kDesignInstance, replacement));
}

TEST_F(DesignStorageTest, SpatialCancellationReadsTheCurrentBorrowedFlag)
{
  DatabaseContext context{design};
  const auto instance = InstanceService(context).create(createInstance("visible", {25, 50}));
  const auto& index = design.instanceIndex();
  const Rect region{0, 0, 100, 100};
  volatile int32_t external = 0;
  const SpatialCancel cancel(&external);
  EXPECT_FALSE(cancel.requested());
  std::atomic<bool> stop{false};
  const SpatialCancel native(&stop);
  for (const int32_t value : {1, -1, 0}) {
    external = value;
    stop.store(cancel.requested());
    EXPECT_EQ(native.requested(), value != 0);
    const auto result = index.queryInstancesPrefix(region, 1, &stop);
    EXPECT_EQ(result.cancelled, value != 0);
    EXPECT_FALSE(result.truncated);
    if (value == 0) {
      EXPECT_EQ(result.handles, std::vector{instance});
    } else {
      EXPECT_TRUE(result.handles.empty());
    }
  }
}

TEST_F(DesignStorageTest, ObserverRejectsServiceMutationOnNotifyingContext)
{
  struct MutatingObserver final : DatabaseObserver
  {
    MutatingObserver(DatabaseContext& context, ConnectivityService& connectivity, ConnectivityService& other_connectivity)
        : context(context), connectivity(connectivity), other_connectivity(other_connectivity)
    {
    }

    void afterChange(const DatabaseChange& change) noexcept override
    {
      if (change.domains != DatabaseChangeDomain::kGeometry)
        return;
      EXPECT_NO_THROW(static_cast<void>(other_connectivity.createNet(DesignNet{.name = "cross_context"})));
      const DatabaseChange nested{.domains = DatabaseChangeDomain::kConnectivity};
      context.notifyBefore(nested);
      context.notifyAfter(nested);
      EXPECT_THROW(static_cast<void>(connectivity.createNet(DesignNet{.name = "reentrant"})), std::logic_error);

      const auto deferred = DatabaseContextBatchTestAccess::deferNotifications(context);
      try {
        static_cast<void>(connectivity.createNet(DesignNet{.name = "reentrant"}));
        ADD_FAILURE() << "Expected deferred mutation during notification to throw";
      } catch (const std::logic_error& error) {
        EXPECT_STREQ(error.what(), "database mutation during notification");
      }
    }

    DatabaseContext& context;
    ConnectivityService& connectivity;
    ConnectivityService& other_connectivity;
  };

  DatabaseContext context{design};
  ConnectivityService connectivity(context);
  DesignStore other_design{tech, library.libraryRegistry()};
  DatabaseContext other_context{other_design};
  ConnectivityService other_connectivity(other_context);
  MutatingObserver mutating{context, connectivity, other_connectivity};
  ChangeObserver observer;
  ChangeObserver other_observer;
  context.addObserver(mutating);
  context.addObserver(observer);
  other_context.addObserver(other_observer);
  const auto revision = context.revision();
  const auto other_revision = other_context.revision();

  context.notifyAfter({.domains = DatabaseChangeDomain::kGeometry});
  EXPECT_FALSE(design.netlistStorage().findNet("reentrant"));
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(observer.before_count, 0u);
  EXPECT_EQ(observer.after_count, 1u);
  EXPECT_TRUE(other_design.netlistStorage().findNet("cross_context"));
  EXPECT_EQ(other_context.revision(), other_revision + 1);
  EXPECT_EQ(other_observer.after_count, 1u);

  const auto net = connectivity.createNet(DesignNet{.name = "published"});
  EXPECT_TRUE(connectivity.deleteNet(net));
  EXPECT_EQ(context.revision(), revision + 3);
  EXPECT_EQ(observer.before_count, 1u);
  EXPECT_EQ(observer.after_count, 3u);
  other_context.removeObserver(other_observer);
  context.removeObserver(observer);
  context.removeObserver(mutating);
}

TEST_F(DesignStorageTest, ObserverChangesDuringDispatchTakeEffectWithoutInvalidatingPendingCallbacks)
{
  struct Subscriptions final : DatabaseObserver
  {
    explicit Subscriptions(DatabaseContext& context) : context(context) {}
    void afterChange(const DatabaseChange&) noexcept override
    {
      context.removeObserver(*this);
      context.removeObserver(*released);
      released.reset();
      context.removeObserver(readded);
      context.addObserver(readded);
      for (auto& observer : added)
        context.addObserver(observer);
      context.removeObserver(added.back());
    }
    DatabaseContext& context;
    std::unique_ptr<ChangeObserver> released = std::make_unique<ChangeObserver>();
    ChangeObserver readded;
    std::array<ChangeObserver, 64> added;
  };

  DatabaseContext context{design};
  Subscriptions changes{context};
  std::array<ChangeObserver, 12> retained;
  context.addObserver(changes);
  context.addObserver(*changes.released);
  context.addObserver(changes.readded);
  for (auto& observer : retained)
    context.addObserver(observer);
  const auto revision = context.revision();
  context.notifyAfter({});
  EXPECT_EQ(changes.released, nullptr);
  EXPECT_EQ(changes.readded.after_count, 0u);
  for (const auto& observer : changes.added)
    EXPECT_EQ(observer.after_count, 0u);
  context.notifyAfter({});
  EXPECT_EQ(context.revision(), revision + 2);
  EXPECT_EQ(changes.readded.after_count, 1u);
  context.removeObserver(changes.readded);
  for (auto& observer : retained) {
    EXPECT_EQ(observer.after_count, 2u);
    context.removeObserver(observer);
  }
  for (auto& observer : changes.added) {
    EXPECT_EQ(observer.after_count, &observer == &changes.added.back() ? 0u : 1u);
    context.removeObserver(observer);
  }
}

TEST_F(DesignStorageTest, NestedNotificationCannotReenterAnEarlierContext)
{
  struct Forwarder final : DatabaseObserver
  {
    explicit Forwarder(DatabaseContext& next) : next(next) {}
    void afterChange(const DatabaseChange& change) noexcept override
    {
      if (++calls == 1)
        next.notifyAfter(change);
    }
    DatabaseContext& next;
    int calls = 0;
  };
  DatabaseContext context{design};
  DesignStore other_design{tech, library.libraryRegistry()};
  DatabaseContext other_context{other_design};
  Forwarder out{other_context};
  Forwarder back{context};
  context.addObserver(out);
  other_context.addObserver(back);
  const auto revision = context.revision();
  const auto other_revision = other_context.revision();
  context.notifyAfter({});
  EXPECT_EQ(out.calls, 1);
  EXPECT_EQ(back.calls, 1);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(other_context.revision(), other_revision + 1);
  other_context.removeObserver(back);
  context.removeObserver(out);
}

TEST_F(DesignStorageTest, NestedDeferredNotificationsSuppressMutationsAndRollback)
{
  DatabaseContext context{design};
  ChangeObserver observer;
  context.addObserver(observer);
  ConnectivityService connectivity(context);
  const auto revision = context.revision();
  {
    const auto write = context.writeGuard();
    const auto deferred = DatabaseContextBatchTestAccess::deferNotifications(context);
    DesignNetId temporary;
    {
      const auto nested = DatabaseContextBatchTestAccess::deferNotifications(context);
      temporary = connectivity.createNet(DesignNet{.name = "temporary"});
      EXPECT_EQ(context.revision(), revision);
    }
    EXPECT_TRUE(connectivity.deleteNet(temporary));
    EXPECT_EQ(context.revision(), revision);
    EXPECT_EQ(observer.before_count, 0u);
    EXPECT_EQ(observer.after_count, 0u);
  }
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(observer.after_count, 0u);

  const auto net = connectivity.createNet(DesignNet{.name = "published"});
  EXPECT_TRUE(connectivity.deleteNet(net));
  EXPECT_EQ(context.revision(), revision + 2);
  EXPECT_EQ(observer.before_count, 1u);
  EXPECT_EQ(observer.after_count, 2u);
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, DeferredNotificationsPreservePermanentGeometryDeletionEvents)
{
  DatabaseContext context{design};
  ChangeObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  const std::array deletions{ShapeHandle::compactWire(1, 0, 0)};
  const DatabaseChange change{.domains = DatabaseChangeDomain::kGeometry, .geometry_deletions = deletions};

  {
    const auto write = context.writeGuard();
    const auto deferred = DatabaseContextBatchTestAccess::deferNotifications(context);
    context.notifyBefore(change);
    EXPECT_EQ(observer.before_count, 1u);
    EXPECT_EQ(context.revision(), revision);
    context.notifyAfter(change);
    EXPECT_EQ(observer.after_count, 1u);
    EXPECT_EQ(context.revision(), revision + 1);
  }
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, DeferredNotificationsOnlySuppressTheBatchingThread)
{
  DatabaseContext context{design};
  ChangeObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  std::latch notifier_started{1};
  std::jthread notifier;
  {
    const auto write = context.writeGuard();
    const auto deferred = DatabaseContextBatchTestAccess::deferNotifications(context);

    notifier = std::jthread([&] {
      notifier_started.count_down();
      context.notifyAfter({.domains = DatabaseChangeDomain::kGeometry});
    });
    notifier_started.wait();
    context.notifyAfter({.domains = DatabaseChangeDomain::kConnectivity});
    EXPECT_EQ(context.revision(), revision);
  }
  notifier.join();
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(observer.after_count, 1u);
  EXPECT_EQ(observer.last_domains, DatabaseChangeDomain::kGeometry);
  context.removeObserver(observer);
}

struct ReadFreezingBatchObserver final : DatabaseObserver
{
  static constexpr auto publication_domains = DatabaseChangeDomain::kConnectivity | DatabaseChangeDomain::kGeometry;
  static constexpr auto concurrent_domain = DatabaseChangeDomain::kConstraints;

  explicit ReadFreezingBatchObserver(DatabaseContext& context) : context(context) {}

  void afterChange(const DatabaseChange& change) noexcept override
  {
    ++after_count;
    if (change.domains == concurrent_domain) {
      const auto read = context.freezeReads();
      froze_reads = true;
      return;
    }
    ASSERT_EQ(change.domains, publication_domains);
    ASSERT_EQ(change.nets.size(), 1u);
    published_net = change.nets.front();
    publication_revision = context.revision();
  }

  DatabaseContext& context;
  uint32_t after_count = 0;
  bool froze_reads = false;
  DesignNetId published_net;
  uint64_t publication_revision = 0;
};

TEST_F(DesignStorageTest, DeferredRollbackCompletesWhileObserverFreezesReads)
{
  DatabaseContext context{design};
  ReadFreezingBatchObserver observer{context};
  context.addObserver(observer);
  const auto revision = context.revision();
  std::latch notifier_started{1};
  std::jthread notifier;

  {
    const auto write = context.writeGuard();
    const auto deferred = DatabaseContextBatchTestAccess::deferNotifications(context);
    notifier = std::jthread([&] {
      notifier_started.count_down();
      context.notifyAfter({.domains = observer.concurrent_domain});
    });
    notifier_started.wait();
    ConnectivityService connectivity(context);
    const auto temporary = connectivity.createNet(DesignNet{.name = "temporary"});
    EXPECT_TRUE(temporary);
    EXPECT_TRUE(connectivity.deleteNet(temporary));
    EXPECT_EQ(context.revision(), revision);
  }
  notifier.join();

  EXPECT_TRUE(observer.froze_reads);
  EXPECT_EQ(observer.after_count, 1u);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_FALSE(design.netlistStorage().findNet("temporary"));
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, DeferredCommitCompletesWhileObserverFreezesReads)
{
  DatabaseContext context{design};
  ReadFreezingBatchObserver observer{context};
  context.addObserver(observer);
  const auto revision = context.revision();
  std::latch contenders_started{2};
  std::latch batch_published{1};
  DesignNetId created_net;
  std::jthread notifier, reader;

  {
    const auto write = context.writeGuard();
    {
      const auto deferred = DatabaseContextBatchTestAccess::deferNotifications(context);
      notifier = std::jthread([&] {
        contenders_started.count_down();
        context.notifyAfter({.domains = observer.concurrent_domain});
      });
      reader = std::jthread([&] {
        contenders_started.count_down();
        const auto read = context.freezeReads();
        EXPECT_TRUE(batch_published.try_wait());
        EXPECT_TRUE(std::as_const(design).netlistStorage().findNet("committed"));
      });
      contenders_started.wait();
      created_net = ConnectivityService(context).createNet(DesignNet{.name = "committed"});
      EXPECT_EQ(context.revision(), revision);
    }
    const std::array nets{created_net};
    context.notifyAfter({.domains = observer.publication_domains, .nets = nets});
    batch_published.count_down();
  }
  notifier.join();
  reader.join();

  EXPECT_TRUE(observer.froze_reads);
  EXPECT_EQ(observer.after_count, 2u);
  EXPECT_TRUE(created_net);
  EXPECT_EQ(observer.published_net, created_net);
  EXPECT_EQ(observer.publication_revision, revision + 1);
  EXPECT_EQ(design.netlistStorage().findNet("committed"), created_net);
  EXPECT_EQ(context.revision(), revision + 2);
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, WriterPublishesAfterConcurrentObserverFreezesReads)
{
  static constexpr char net_name[] = "published_after_observer";
  struct ReadFreezingObserver final : DatabaseObserver
  {
    explicit ReadFreezingObserver(DatabaseContext& context) : context(context) {}

    void afterChange(const DatabaseChange& change) noexcept override
    {
      if (change.domains == DatabaseChangeDomain::kConnectivity) {
        ASSERT_EQ(change.nets.size(), 1u);
        published_net = change.nets.front();
        return;
      }
      ASSERT_EQ(change.domains, DatabaseChangeDomain::kGeometry);
      entered_callback.count_down();
      writer_started.wait();
      // Let the writer reach writeGuard() while this callback holds the observer mutex.
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const auto read = context.freezeReads();
      EXPECT_FALSE(std::as_const(context.design()).netlistStorage().findNet(net_name));
      froze_reads = true;
    }

    DatabaseContext& context;
    std::latch entered_callback{1};
    std::latch writer_started{1};
    DesignNetId published_net;
    bool froze_reads = false;
  };

  DatabaseContext context{design};
  ReadFreezingObserver observer{context};
  context.addObserver(observer);

  DesignNetId created_net;
  std::thread notifier([&] { context.notifyAfter({.domains = DatabaseChangeDomain::kGeometry}); });
  std::thread writer([&] {
    observer.entered_callback.wait();
    observer.writer_started.count_down();
    created_net = ConnectivityService(context).createNet(DesignNet{.name = net_name});
  });
  notifier.join();
  writer.join();

  EXPECT_TRUE(observer.froze_reads);
  EXPECT_TRUE(created_net);
  EXPECT_EQ(design.netlistStorage().findNet(net_name), created_net);
  EXPECT_EQ(observer.published_net, created_net);
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, NativeWriteGuardThenServiceWriteCompletesUnderContextContention)
{
  DatabaseContext context{design};
  ChangeObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  std::latch native_locked{1};
  std::latch contender_started{1};
  DesignNetId native_net;
  DesignNetId contender_net;

  std::jthread native_owner([&] {
    const auto write = design.writeGuard();
    native_locked.count_down();
    contender_started.wait();
    // Give the contender time to reach writeGuard() while the native write is active.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    native_net = ConnectivityService(context).createNet(DesignNet{.name = "from_native_owner"});
  });
  std::jthread contender([&] {
    native_locked.wait();
    contender_started.count_down();
    contender_net = ConnectivityService(context).createNet(DesignNet{.name = "from_contender"});
  });
  native_owner.join();
  contender.join();

  ASSERT_TRUE(native_net);
  ASSERT_TRUE(contender_net);
  const auto& netlist = std::as_const(design).netlistStorage();
  EXPECT_EQ(netlist.findNet("from_native_owner"), native_net);
  EXPECT_EQ(netlist.findNet("from_contender"), contender_net);
  EXPECT_EQ(observer.after_count, 2u);
  EXPECT_EQ(observer.last_domains, DatabaseChangeDomain::kConnectivity);
  EXPECT_EQ(context.revision(), revision + 2);
  context.removeObserver(observer);
}

}  // namespace
}  // namespace eccdb
