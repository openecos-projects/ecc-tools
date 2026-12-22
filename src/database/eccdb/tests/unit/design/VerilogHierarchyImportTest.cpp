// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#ifdef __linux__
#include <sys/inotify.h>
#include <unistd.h>

#include <array>
#include <cstring>
#endif

#include "../../io/def/RoutedDefFixture.h"
#include "database/Database.h"
#include "design/DesignStore.h"
#include "import/verilog/VerilogNetlistImportService.h"

namespace eccdb {
namespace {

constexpr auto kNested = R"(module top(input A, output Y);
  middle u(.A(A), .Y(Y));
endmodule
module middle(input A, output Y);
  inner v(.A(A), .Y(Y));
endmodule
module inner(input A, output Y);
  wire local_net;
  INVX1 x(.A(A), .Y(local_net));
  INVX1 y(.A(local_net), .Y(Y));
endmodule
)";

TEST(VerilogHierarchyImportTest, PreservesScopesAndFlattensConnectivity)
{
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  auto database = Database::open({.input = LefVerilogInput{{lef}, temporary.write("base.v", "module top; endmodule")}});
  const auto input = temporary.write("nested.v", kNested);
  VerilogNetlistImportService importer(database.context());
  const auto& netlist = database.context().design().netlistStorage();
  const auto detached = importer.import({.file = input, .flatten_hierarchy = false});
  ASSERT_NE(detached.hierarchy, nullptr);
  EXPECT_TRUE(netlist.instances().empty());
  EXPECT_TRUE(netlist.nets().empty());
  const auto& design = database.context().design();
  DesignStore projected(design.techRegistry(), design.libraryRegistry());
  detached.hierarchy->flattenTo(projected.netlistStorage());
  EXPECT_TRUE(projected.netlistStorage().findInstance("u/v/x"));
  EXPECT_TRUE(projected.netlistStorage().findRegularNet("u/v/local_net"));

  const auto result = importer.import(input);
  EXPECT_EQ(result.instances, 2);
  EXPECT_EQ(result.instance_terms, 4);
  EXPECT_EQ(result.block_terms, 2);
  EXPECT_EQ(result.nets, 3);
  const auto first = netlist.findInstance("u/v/x");
  const auto second = netlist.findInstance("u/v/y");
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  const auto local = netlist.findNet("u/v/local_net");
  ASSERT_TRUE(local);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(first, "Y")).net, local);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(second, "A")).net, local);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(first, "A")).net, netlist.blockTerm(netlist.findBlockTerm("A")).net);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(second, "Y")).net, netlist.blockTerm(netlist.findBlockTerm("Y")).net);
}

TEST(VerilogHierarchyImportTest, ErrorsPreserveAnExistingDesignAndObserverRevision)
{
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  const auto base = temporary.write("base.v", "module top(input KEEP); INVX1 saved(.A(KEEP)); endmodule");
  auto database = Database::open({.input = LefVerilogInput{{lef}, base}});
  auto& context = database.context();
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  const auto instances = netlist.instances();
  const auto nets = netlist.nets();
  const auto terms = netlist.blockTerms();
  const auto revision = context.revision();
  const auto epoch = design.designRegistry().geometryEpoch();

  for (const auto* text : {
           "module top(input A); INVX1 new_leaf(.A(A)); missing bad(.A(A)); endmodule",
           "module top(input A); INVX1 new_leaf(.A(A)); INVX1 bad(.MISSING(A)); endmodule",
           "module top(input A); INVX1 new_leaf(.A(A)); INVX1 saved(.A(A)); endmodule",
           "module top(input A); INVX1 new_leaf(.A(A))",
       }) {
    VerilogNetlistImportService importer(context);
    EXPECT_THROW(static_cast<void>(importer.import(temporary.write("bad.v", text))), VerilogNetlistImportError);
    EXPECT_EQ(netlist.instances(), instances);
    EXPECT_EQ(netlist.nets(), nets);
    EXPECT_EQ(netlist.blockTerms(), terms);
    EXPECT_EQ(context.revision(), revision);
    EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
    EXPECT_EQ(design.globalStorage().info().name, "top");
  }
}

#ifdef __linux__
TEST(VerilogHierarchyImportTest, DatabaseOpenReadsEachLefOnceForBothInputTypes)
{
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  const auto def = temporary.write("routed.def", test::kRoutedDef);
  const auto verilog = temporary.write("nested.v", kNested);

  struct Monitor
  {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    ~Monitor()
    {
      if (fd != -1)
        close(fd);
    }
  } monitor;
  ASSERT_GE(monitor.fd, 0);
  // CLOSE events prevent the kernel from coalescing consecutive OPEN events.
  ASSERT_GE(inotify_add_watch(monitor.fd, lef.c_str(), IN_OPEN | IN_CLOSE_NOWRITE), 0);
  const auto opens = [&] {
    std::array<char, 4096> buffer;
    const auto count = read(monitor.fd, buffer.data(), buffer.size());
    int opened = 0;
    for (ssize_t offset = 0; offset < count;) {
      inotify_event event{};
      std::memcpy(&event, buffer.data() + offset, sizeof(event));
      if ((event.mask & IN_OPEN) != 0)
        ++opened;
      offset += sizeof(event) + event.len;
    }
    return opened;
  };

  const auto physical = Database::open({.input = LefDefInput{{lef}, def}});
  EXPECT_EQ(opens(), 1);
  EXPECT_EQ(physical.context().design().netlistStorage().instanceCount(), 1);
  const auto logical = Database::open({.input = LefVerilogInput{{lef}, verilog}});
  EXPECT_EQ(opens(), 1);
  EXPECT_EQ(logical.context().design().netlistStorage().instanceCount(), 2);
}
#endif

}  // namespace
}  // namespace eccdb
