// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>
#include <omp.h>

#include <array>
#include <barrier>
#include <thread>

#include "DelayCache.hpp"
#include "DelayCalculator.hpp"
#include "Logger.hpp"
#include "SharedDriverResultCache.hpp"
#include "Utility.hpp"

namespace {
using namespace ipw;

const ArcDriverKey kDriver{"net", AnalysisType::kMax, TransType::kRise, 0.25};
constexpr std::array kResets{&DelayCalculator::destroy, &DelayCalculator::init};

class DelayCacheTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    Logger::initInst();
    Utility::initInst();
    DelayCalculator::initInst();
    PWDC.init();
  }

  void TearDown() override
  {
    PWDC.destroy();
    DelayCalculator::destroyInst();
    Utility::destroyInst();
    Logger::destroyInst();
  }
};

TEST_F(DelayCacheTest, ClearsSharedResultsAndCallingThreadImmediately)
{
  auto& shared = SharedDriverResultCache::getInst();
  using Kind = SharedDriverResultCache::Kind;
  for (auto reset : kResets) {
    auto& local = DelayCache::threadCache();
    local.parasiticGraph(kDriver.name);
    for (auto kind : {Kind::kArnoldi, Kind::kDmp}) {
      shared.insert(kind, kDriver, {});
      EXPECT_NE(shared.find(kind, kDriver), nullptr);
    }

    (PWDC.*reset)();

    // Do not reacquire threadCache(): the caller must already have dropped its graph.
    EXPECT_TRUE(local.parasiticGraph(kDriver.name).second);
    EXPECT_FALSE(DelayCache::threadCache().parasiticGraph(kDriver.name).second);
    EXPECT_EQ(shared.find(Kind::kArnoldi, kDriver), nullptr);
    EXPECT_EQ(shared.find(Kind::kDmp, kDriver), nullptr);
  }
}

// Reuse identical keys across resets, as when only the SPEF changes.
void expectFreshAndPopulate()
{
  auto& cache = DelayCache::threadCache();
  EXPECT_TRUE(cache.parasiticGraph(kDriver.name).second);
  EXPECT_FALSE(DelayCache::threadCache().parasiticGraph(kDriver.name).second);
  auto& corner = cache.parasiticCornerState(kDriver.name, kDriver.analysis_type, kDriver.trans_type);
  EXPECT_TRUE(corner.node_pin_cap.empty());
  corner.node_pin_cap.push_back(0.5);

  const ParasiticModelKey model{&kDriver.name, 0, kDriver.analysis_type, kDriver.trans_type};
  const ArcTimingKey arc{"out", nullptr, kDriver.analysis_type, kDriver.trans_type, 0.1};
  auto mark = [](auto& entry) {
    EXPECT_FALSE(entry.get_is_valid());
    entry.set_is_valid(true);
  };
  auto result = [] { return ParasiticDelayResult{}; };
  mark(cache.dmpModel(model, [] { return ParasiticDmpModel{}; }));
  mark(cache.arnoldiModel(model, [] { return ParasiticArnoldiModel{}; }));
  mark(cache.dmpTimingResult(arc, result));
  mark(cache.arnoldiTimingResult(arc, result));
  mark(cache.inputPortResult(kDriver, result));
}

TEST_F(DelayCacheTest, InvalidatesLiveStdThread)
{
  std::barrier sync(2);
  std::thread worker([&] {
    expectFreshAndPopulate();
    for (std::size_t i = 0; i < kResets.size(); ++i) {
      sync.arrive_and_wait();
      sync.arrive_and_wait();
      expectFreshAndPopulate();
    }
  });
  for (auto reset : kResets) {
    sync.arrive_and_wait();
    (PWDC.*reset)();
    sync.arrive_and_wait();
  }
  worker.join();
}

TEST_F(DelayCacheTest, InvalidatesLiveOpenMpWorkers)
{
  // One team throughout: a runtime that replaces workers between regions cannot mask stale TLS.
#pragma omp parallel num_threads(3)
  {
    EXPECT_GT(omp_get_num_threads(), 1);
    expectFreshAndPopulate();
    for (auto reset : kResets) {
#pragma omp barrier
#pragma omp master
      {
        (PWDC.*reset)();
      }
#pragma omp barrier
      expectFreshAndPopulate();
    }
  }
}

}  // namespace
