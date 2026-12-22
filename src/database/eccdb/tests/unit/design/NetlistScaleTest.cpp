// SPDX-License-Identifier: MulanPSL-2.0

#include <chrono>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif

#include "DesignTestFixture.h"

namespace eccdb {
namespace {

#ifdef __linux__
std::size_t residentBytes()
{
  std::ifstream statm("/proc/self/statm");
  std::size_t pages = 0;
  std::size_t resident_pages = 0;
  statm >> pages >> resident_pages;
  return resident_pages * static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
}

TEST_F(DesignStorageTest, MillionInstanceMemoryRegression)
{
  if constexpr (ActiveDesignEntitySchema::mode == DesignEntityMode::kExtended64) {
    constexpr uint32_t kInstances = 1'000'000;
    auto& netlist = design.netlistStorage();
    const auto before = residentBytes();
    for (uint32_t i = 0; i < kInstances; ++i) {
      static_cast<void>(netlist.createInstance(createInstance("u" + std::to_string(i))));
    }
    const auto after = residentBytes();
    ASSERT_GT(after, before);
    constexpr double kMiB = 1024.0 * 1024.0;
    const auto delta = after - before;
    std::cout << std::fixed << std::setprecision(6) << "WP03 RSS baseline " << before / kMiB << " MiB, total " << after / kMiB
              << " MiB, delta " << delta / kMiB << " MiB, "
              << static_cast<double>(delta) / kInstances << " bytes/instance\n";
    EXPECT_EQ(netlist.instanceCount(), kInstances);
    EXPECT_EQ(netlist.instanceTermCount(), 2 * kInstances);
    EXPECT_TRUE(netlist.findInstanceTerm(netlist.findInstance("u999999"), "Y"));
#ifndef __SANITIZE_ADDRESS__
    // The pre-WP-03 workload uses about 809 bytes per instance.
    EXPECT_LT(delta, 650 * kInstances);
#endif
  }
}
#endif

TEST_F(DesignStorageTest, UnlinksFiftyThousandPinsThroughReversePositions)
{
  constexpr uint32_t kPins = 50'000;
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet({.name = "high_fanout"});
  const auto replacement = netlist.createNet({.name = "replacement"});
  std::vector<DesignInstanceTermId> pins;
  pins.reserve(kPins);
  for (uint32_t i = 0; i < kPins; ++i) {
    const auto instance = netlist.createInstance(createInstance("u" + std::to_string(i)));
    const auto pin = netlist.findInstanceTerm(instance, input_term);
    pins.push_back(pin);
    netlist.connect(pin, net);
  }
  ASSERT_EQ(netlist.instanceTerms(net).size(), kPins);
  const auto first = std::chrono::steady_clock::now();
  for (uint32_t i = 0; i < kPins; ++i) {
    // 137 and 50000 are coprime. Exercise moved slots throughout the vector.
    netlist.disconnect(pins[(i * 137u) % kPins], net);
  }
  const auto elapsed = std::chrono::steady_clock::now() - first;
  std::cout << "WP03 " << kPins << " unlinks in " << std::chrono::duration<double, std::milli>(elapsed).count() << " ms\n";
  EXPECT_TRUE(netlist.instanceTerms(net).empty());
  for (const auto pin : pins) {
    EXPECT_FALSE(netlist.instanceTerm(pin).net);
  }
  netlist.replaceConnections(net, pins, {});
  netlist.replaceConnections(replacement, std::span{pins}.first(kPins / 2), {});
  netlist.disconnect(pins.back(), net);
  netlist.disconnect(pins.front(), replacement);
  EXPECT_EQ(netlist.instanceTerms(net).size(), kPins / 2 - 1);
  EXPECT_EQ(netlist.instanceTerms(replacement).size(), kPins / 2 - 1);
}

}  // namespace
}  // namespace eccdb
