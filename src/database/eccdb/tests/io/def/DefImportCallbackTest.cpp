#include <gtest/gtest.h>

#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "RoutedDefFixture.h"
#include "def/DefDesignImporter.h"
#include "def/detail/DefImportContext.h"
#include "defrData.hpp"
#include "library/LibraryStore.h"

namespace LefDefParser {
extern defrContext defContext;
}

namespace eccdb {
namespace {

using namespace LefDefParser;

class DefImportCallbackTest : public testing::Test
{
 protected:
  void captureCallbacks()
  {
    ASSERT_NE(defContext.callbacks, nullptr);
    callbacks = *defContext.callbacks;
  }

  void SetUp() override
  {
    test::TemporaryDirectory files;
    const auto input = files.write("callbacks.def", R"(VERSION 5.8 ;
DESIGN callbacks ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 200 ) ;
END DESIGN
)");
    DesignStore source{tech, library.libraryRegistry()};
    auto& registry = source.designRegistry().registry();
    entt::scoped_connection capture{registry.on_construct<DesignDieArea>().connect<&DefImportCallbackTest::captureCallbacks>(*this)};
    DefDesignImporter(source).import(input);
    ASSERT_TRUE(source.globalStorage().hasDieArea());
    ASSERT_NE(callbacks.DieAreaCbk, nullptr);
  }

  void expectFailure(int status, std::string_view message)
  {
    EXPECT_EQ(status, 1);
    ASSERT_TRUE(context.callback_failure);
    try {
      std::rethrow_exception(std::exchange(context.callback_failure, nullptr));
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(error.what(), message);
    }
  }

  void checkObjectEvent(auto callback, defrCallbackType_e type, auto& record, const char* section)
  {
    SCOPED_TRACE(section);
    ASSERT_NE(callback, nullptr);
    const auto message = std::string("invalid SI2 ") + section + " callback";
    expectFailure(callback(defrUnspecifiedCbkType, &record, &context), message);
    expectFailure(callback(type, nullptr, &context), message);
  }

  TechRegistry tech;
  LibraryStore library{tech};
  DesignStore design{tech, library.libraryRegistry()};
  def_detail::DirectContext context{design};
  defrCallbacks callbacks;
  defrSettings settings;
  defrSession session;
  defrData data{&callbacks, &settings, &session};
};

TEST_F(DefImportCallbackTest, RejectsMisdirectedOrMissingFloorplanEventsBeforePublishingRecords)
{
  checkObjectEvent(callbacks.DieAreaCbk, defrDieAreaCbkType, data.DieArea, "DIEAREA");
  checkObjectEvent(callbacks.RowCbk, defrRowCbkType, data.Row, "ROW");
  checkObjectEvent(callbacks.TrackCbk, defrTrackCbkType, data.Track, "TRACKS");
  checkObjectEvent(callbacks.GcellGridCbk, defrGcellGridCbkType, data.GcellGrid, "GCELLGRID");
  checkObjectEvent(callbacks.RegionCbk, defrRegionCbkType, data.Region, "REGION");
  checkObjectEvent(callbacks.BlockageCbk, defrBlockageCbkType, data.Blockage, "BLOCKAGE");
  EXPECT_FALSE(design.globalStorage().hasDieArea());
  EXPECT_EQ(design.floorplanStorage().rowCount(), 0u);
  EXPECT_EQ(design.floorplanStorage().trackGridCount(), 0u);
  EXPECT_EQ(design.floorplanStorage().gcellGridCount(), 0u);
  EXPECT_EQ(design.constraintStorage().regionCount(), 0u);
  EXPECT_EQ(design.constraintStorage().blockageCount(), 0u);
}

TEST_F(DefImportCallbackTest, RejectsSinglePointDieAreaAndAcceptsTheCompletedRectangle)
{
  data.Geometries.startList(10, 20);
  data.DieArea.addPoint(&data.Geometries);
  expectFailure(callbacks.DieAreaCbk(defrDieAreaCbkType, &data.DieArea, &context), "DIEAREA requires at least two points");
  EXPECT_FALSE(design.globalStorage().hasDieArea());

  data.Geometries.addToList(110, 220);
  data.DieArea.addPoint(&data.Geometries);
  ASSERT_EQ(callbacks.DieAreaCbk(defrDieAreaCbkType, &data.DieArea, &context), 0);
  ASSERT_TRUE(design.globalStorage().hasDieArea());
  EXPECT_EQ(design.globalStorage().dieArea().boundary, (std::vector<Point>{{10, 20}, {110, 220}}));
}

TEST_F(DefImportCallbackTest, PreservesPendingGroupAcrossRejectedEventsAndCommitsOnlyItsMembers)
{
  ASSERT_NE(callbacks.GroupNameCbk, nullptr);
  ASSERT_NE(callbacks.GroupMemberCbk, nullptr);
  ASSERT_NE(callbacks.GroupCbk, nullptr);
  const auto master = library.cellMasterStorage().createCellMaster({.name = "INVX1"});
  const auto member = design.netlistStorage().createInstance({.name = "cell1", .master = master});
  ASSERT_TRUE(design.netlistStorage().createInstance({.name = "other", .master = master}));
  data.Group.setup("logic");
  expectFailure(callbacks.GroupNameCbk(defrGroupMemberCbkType, "logic", &context), "invalid SI2 GROUP name callback");
  expectFailure(callbacks.GroupMemberCbk(defrGroupMemberCbkType, "other", &context), "invalid SI2 GROUP member callback");
  expectFailure(callbacks.GroupCbk(defrGroupCbkType, &data.Group, &context), "invalid SI2 GROUP callback");
  EXPECT_FALSE(context.current_group);
  EXPECT_EQ(design.constraintStorage().groupCount(), 0u);

  ASSERT_EQ(callbacks.GroupNameCbk(defrGroupNameCbkType, "logic", &context), 0);
  ASSERT_EQ(callbacks.GroupMemberCbk(defrGroupMemberCbkType, "cell*", &context), 0);
  expectFailure(callbacks.GroupNameCbk(defrGroupNameCbkType, "replacement", &context), "invalid SI2 GROUP name callback");
  expectFailure(callbacks.GroupMemberCbk(defrGroupNameCbkType, "other", &context), "invalid SI2 GROUP member callback");
  checkObjectEvent(callbacks.GroupCbk, defrGroupCbkType, data.Group, "GROUP");
  ASSERT_TRUE(context.current_group);
  EXPECT_EQ(context.current_group->name, "logic");
  EXPECT_EQ(context.current_group->member_patterns, (std::vector<std::string>{"cell*"}));
  EXPECT_EQ(design.constraintStorage().groupCount(), 0u);

  ASSERT_EQ(callbacks.GroupCbk(defrGroupCbkType, &data.Group, &context), 0);
  EXPECT_FALSE(context.current_group);
  EXPECT_TRUE(context.pending_group_regions.empty());
  const auto& constraints = design.constraintStorage();
  ASSERT_EQ(constraints.groupCount(), 1u);
  const auto group = constraints.findGroup("logic");
  ASSERT_TRUE(group);
  EXPECT_EQ(constraints.group(group).instances, (std::vector<DesignInstanceId>{member}));
}

}
}
