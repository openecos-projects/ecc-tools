// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "DesignTestFixture.h"

namespace eccdb {
namespace {

struct InstanceTermTestMarker
{
  int value = 0;
};

TEST_F(DesignStorageTest, BlockPinsHaveIndependentIdentityAndOwnedLifecycle)
{
  auto& netlist = design.netlistStorage();
  const auto terminal = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {{.flags = DesignBlockPinFlag::kExplicit,
        .rectangles = {{.layer = layer, .rectangle = {0, 0, 20, 20}}}},
       {.flags = DesignBlockPinFlag::kExplicit,
        .rectangles = {{.layer = layer, .rectangle = {100, 0, 120, 20}}}}});
  const auto ids = netlist.blockPins(terminal);
  ASSERT_EQ(ids.size(), 2u);
  const auto first = ids[0];
  const auto second = ids[1];
  EXPECT_NE(first.entity(), terminal.entity());
  EXPECT_NE(first, second);
  EXPECT_TRUE(design.designRegistry().registry().all_of<DesignBlockPin>(first.entity()));
  EXPECT_EQ(netlist.blockPin(first).term, terminal);
  EXPECT_EQ(netlist.blockPin(second).term, terminal);
  const auto first_shape = netlist.blockPin(first).rectangles.front();
  const auto original_second_shape = netlist.blockPin(second).rectangles.front();
  EXPECT_EQ(first_shape.rectangle, (Rect{0, 0, 20, 20}));

  auto changed = netlist.blockPin(second);
  changed.term = {};
  changed.rectangles = {{.layer = layer, .rectangle = {200, 0, 220, 20}}};
  netlist.updateBlockPin(second, changed);
  EXPECT_EQ(netlist.blockPin(second).term, terminal);
  EXPECT_EQ(netlist.blockPin(first).rectangles.front(), first_shape);
  const auto updated_second_shape = netlist.blockPin(second).rectangles.front();
  EXPECT_EQ(updated_second_shape.rectangle, (Rect{200, 0, 220, 20}));
  EXPECT_NE(updated_second_shape, original_second_shape);

  auto metadata = netlist.blockTerm(terminal);
  metadata.direction = DesignBlockTermDirection::kInput;
  netlist.updateBlockTerm(terminal, metadata);
  EXPECT_EQ(netlist.blockPins(terminal)[1], second);
  EXPECT_TRUE(netlist.destroyBlockPin(first));
  EXPECT_FALSE(netlist.contains(first));
  ASSERT_EQ(netlist.blockPins(terminal).size(), 1u);
  EXPECT_EQ(netlist.blockPins(terminal).front(), second);
  const auto replacement = netlist.createBlockPin(terminal, changed);
  EXPECT_NE(replacement, first);
  EXPECT_FALSE(netlist.contains(first));
  EXPECT_EQ(netlist.blockPin(replacement).term, terminal);
  EXPECT_EQ(netlist.blockPinCount(), 2u);
  EXPECT_TRUE(netlist.destroyBlockTerm(terminal));
  EXPECT_FALSE(netlist.contains(second));
  EXPECT_FALSE(netlist.contains(replacement));
  EXPECT_EQ(netlist.blockPinCount(), 0u);
}

TEST_F(DesignStorageTest, AppendingExplicitBlockPinsUsesGeometricOwnerCapacity)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto term = netlist.createBlockTerm(DesignBlockTerm{.name = "MULTI_PORT"});
  std::vector<DesignBlockPinId> created;
  created.reserve(17);

  for (int32_t index = 0; index < 17; ++index) {
    const auto& before = registry.get<const DesignBlockTerm>(term.entity()).pins;
    const auto old_size = before.size();
    const auto old_capacity = before.capacity();
    const auto id = netlist.createBlockPin(
        term,
        DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                            .rectangles = {{.layer = layer, .rectangle = {index * 20, 0, index * 20 + 10, 10}}}});
    created.push_back(id);

    const auto& pins = registry.get<const DesignBlockTerm>(term.entity()).pins;
    ASSERT_EQ(pins.size(), old_size + 1u);
    EXPECT_EQ(pins.back(), id);
    if (old_size == old_capacity) {
      EXPECT_GE(pins.capacity(), old_capacity == 0u ? 1u : old_capacity * 2u);
    } else {
      EXPECT_EQ(pins.capacity(), old_capacity);
    }
  }

  const std::vector<DesignBlockPinId> ports{netlist.blockPins(term).begin(), netlist.blockPins(term).end()};
  EXPECT_EQ(ports, created);
  for (const auto id : created) {
    EXPECT_TRUE(netlist.contains(id));
    EXPECT_EQ(netlist.blockPin(id).term, term);
  }
}

TEST_F(DesignStorageTest, RollsBackBlockTermWhenALaterBlockPinIsInvalid)
{
  auto& netlist = design.netlistStorage();
  const auto term_count = netlist.blockTermCount();
  const auto pin_count = netlist.blockPinCount();
  EXPECT_THROW(
      (void) netlist.createBlockTerm(
          DesignBlockTerm{.name = "IN"},
          {{.flags = DesignBlockPinFlag::kExplicit,
            .rectangles = {{.layer = layer, .rectangle = {0, 0, 20, 20}}}},
           {.flags = DesignBlockPinFlag::kExplicit,
            .rectangles = {{.layer = {}, .rectangle = {100, 0, 120, 20}}}}}),
      std::invalid_argument);
  EXPECT_FALSE(netlist.findBlockTerm("IN"));
  EXPECT_EQ(netlist.blockTermCount(), term_count);
  EXPECT_EQ(netlist.blockPinCount(), pin_count);
  EXPECT_NO_THROW(netlist.rebuildNameIndexes());

  const auto replacement = netlist.createBlockTerm(DesignBlockTerm{.name = "IN"});
  EXPECT_EQ(netlist.findBlockTerm("IN"), replacement);
  EXPECT_TRUE(netlist.blockPins(replacement).empty());
}

TEST_F(DesignStorageTest, MaterializesInstancePinsAndConnectsBothPinKinds)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1", Point{200, 400}));
  const auto signal = netlist.createNet(DesignNet{.name = "n1", .use = DesignSignalUse::kSignal});
  const auto power = netlist.createSpecialNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower});
  const auto io = netlist.createBlockTerm(DesignBlockTerm{.name = "IN",
                                                  .direction = DesignBlockTermDirection::kInput,
                                                  .use = DesignSignalUse::kSignal},
                                                  {{.flags = DesignBlockPinFlag::kHasPlacement,
                                                             .placement_status = DesignPlacementStatus::kFixed,
                                                             .origin = {0, 500},
                                                             .rectangles = {{.layer = layer, .rectangle = {-10, -10, 10, 10}}}}});

  ASSERT_EQ(netlist.instanceTerms(instance).size(), 2u);
  const auto a = netlist.findInstanceTerm(instance, input_term);
  const auto y = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(a);
  ASSERT_TRUE(y);
  EXPECT_EQ(netlist.instanceTerm(a).instance, instance);
  EXPECT_EQ(netlist.instanceTerm(y).master_term, output_term);

  netlist.connect(a, signal);
  netlist.connect(io, signal);
  netlist.connect(y, power);
  netlist.connect(a, power);
  netlist.connect(io, power);

  ASSERT_EQ(netlist.instanceTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), a);
  ASSERT_EQ(netlist.blockTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(signal).front(), io);
  const auto power_pins = netlist.instanceTerms(power);
  ASSERT_EQ(power_pins.size(), 2u);
  EXPECT_NE(std::find(power_pins.begin(), power_pins.end(), a), power_pins.end());
  EXPECT_NE(std::find(power_pins.begin(), power_pins.end(), y), power_pins.end());
  ASSERT_EQ(netlist.blockTerms(power).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(power).front(), io);
  EXPECT_EQ(netlist.instanceTerm(a).net, signal);
  EXPECT_EQ(netlist.instanceTerm(a).special_net, power);
  EXPECT_EQ(netlist.blockTerm(io).net, signal);
  EXPECT_EQ(netlist.blockTerm(io).special_net, power);
  EXPECT_TRUE(netlist.isSpecialNet(power));
  EXPECT_FALSE(netlist.isSpecialNet(signal));
  EXPECT_EQ(netlist.regularNets().size(), 1u);
  EXPECT_EQ(netlist.specialNets().size(), 1u);
  EXPECT_TRUE(netlist.referencesMaster(master));
  EXPECT_TRUE(netlist.referencesMasterTerm(input_term));
  EXPECT_EQ(netlist.instanceCount(), 1u);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_EQ(netlist.blockTermCount(), 1u);
  EXPECT_EQ(netlist.netCount(), 2u);

  std::vector<DesignInstanceTermId> visited_instance_pins;
  netlist.forEachInstanceTerm([&](DesignInstanceTermId id, const DesignInstanceTerm& pin) {
    visited_instance_pins.push_back(id);
    EXPECT_EQ(pin.instance, instance);
  });
  EXPECT_EQ(visited_instance_pins.size(), 2u);
  EXPECT_NE(std::find(visited_instance_pins.begin(), visited_instance_pins.end(), a), visited_instance_pins.end());
  EXPECT_NE(std::find(visited_instance_pins.begin(), visited_instance_pins.end(), y), visited_instance_pins.end());

  std::vector<DesignBlockTermId> visited_io_pins;
  netlist.forEachBlockTerm([&](DesignBlockTermId id, const DesignBlockTerm& pin) {
    visited_io_pins.push_back(id);
    EXPECT_EQ(pin.name, "IN");
  });
  EXPECT_EQ(visited_io_pins, (std::vector<DesignBlockTermId>{io}));

  std::vector<DesignInstanceId> visited_instances;
  netlist.forEachInstance([&](DesignInstanceId id, const DesignInstance& value, std::span<const DesignInstanceTermId> pins) {
    visited_instances.push_back(id);
    EXPECT_EQ(value.name, "u1");
    EXPECT_EQ(pins.size(), 2u);
  });
  EXPECT_EQ(visited_instances.size(), 1u);
  EXPECT_EQ(visited_instances.front(), instance);

  std::vector<DesignNetId> visited_regular_nets;
  netlist.forEachRegularNet([&](DesignNetId id, const DesignNet& value) {
    visited_regular_nets.push_back(id);
    EXPECT_EQ(value.name, "n1");
  });
  EXPECT_EQ(visited_regular_nets, (std::vector<DesignNetId>{signal}));

  std::vector<DesignNetId> visited_special_nets;
  netlist.forEachSpecialNet([&](DesignNetId id, const DesignNet& value) {
    visited_special_nets.push_back(id);
    EXPECT_EQ(value.name, "VDD");
  });
  EXPECT_EQ(visited_special_nets, (std::vector<DesignNetId>{power}));

  EXPECT_FALSE(netlist.destroyNet(signal));
  EXPECT_FALSE(netlist.destroyInstance(instance));
  EXPECT_FALSE(netlist.destroyBlockTerm(io));

  netlist.disconnect(a, signal);
  netlist.disconnect(io, signal);
  EXPECT_EQ(netlist.instanceTerm(a).special_net, power);
  EXPECT_EQ(netlist.blockTerm(io).special_net, power);
  netlist.disconnect(a);
  netlist.disconnect(io);
  netlist.disconnect(y);
  EXPECT_TRUE(netlist.destroyNet(signal));
  EXPECT_TRUE(netlist.destroyNet(power));
  EXPECT_TRUE(netlist.destroyBlockTerm(io));
  EXPECT_TRUE(netlist.destroyInstance(instance));
  EXPECT_EQ(netlist.instanceTermCount(), 0u);
}

TEST_F(DesignStorageTest, ReconnectsBothPinKindsAfterExplicitDisconnect)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto pin = netlist.findInstanceTerm(instance, "A");
  const auto io = netlist.createBlockTerm(DesignBlockTerm{.name = "IN"});
  const auto signal = netlist.createNet(DesignNet{.name = "n1"});
  const auto next_signal = netlist.createNet(DesignNet{.name = "n2"});
  const auto power = netlist.createSpecialNet(DesignNet{.name = "VDD"});
  const auto next_power = netlist.createSpecialNet(DesignNet{.name = "VDD2"});

  for (const auto [original, replacement] : {std::pair{signal, next_signal}, std::pair{power, next_power}}) {
    netlist.connect(pin, original);
    netlist.connect(io, original);
    ASSERT_EQ(netlist.instanceTerms(original).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(original).front(), pin);
    ASSERT_EQ(netlist.blockTerms(original).size(), 1u);
    EXPECT_EQ(netlist.blockTerms(original).front(), io);
    EXPECT_FALSE(registry.all_of<DesignNetInstanceTerms>(replacement.entity()));
    EXPECT_FALSE(registry.all_of<DesignNetBlockTerms>(replacement.entity()));

    netlist.disconnect(pin, original);
    netlist.disconnect(io, original);
    EXPECT_TRUE(netlist.instanceTerms(original).empty());
    EXPECT_TRUE(netlist.blockTerms(original).empty());
    netlist.connect(pin, replacement);
    netlist.connect(io, replacement);
    ASSERT_EQ(netlist.instanceTerms(replacement).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(replacement).front(), pin);
    ASSERT_EQ(netlist.blockTerms(replacement).size(), 1u);
    EXPECT_EQ(netlist.blockTerms(replacement).front(), io);
  }

  EXPECT_EQ(netlist.instanceTerm(pin).net, next_signal);
  EXPECT_EQ(netlist.instanceTerm(pin).special_net, next_power);
  EXPECT_EQ(netlist.blockTerm(io).net, next_signal);
  EXPECT_EQ(netlist.blockTerm(io).special_net, next_power);
}

TEST_F(DesignStorageTest, StoresIndependentInstanceTermEntitiesAndInvalidatesDeletedIds)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto first_pin = netlist.findInstanceTerm(first, "A");
  const auto& terms = registry.get<const DesignInstanceTerms>(first.entity());
  ASSERT_EQ(terms.values.size(), 2u);
  EXPECT_EQ(terms.values.front(), first_pin);
  ASSERT_TRUE(registry.valid(first_pin.entity()));
  ASSERT_TRUE(registry.all_of<DesignInstanceTerm>(first_pin.entity()));
  const auto* pin = &registry.get<const DesignInstanceTerm>(first_pin.entity());
  ASSERT_NE(pin, nullptr);
  EXPECT_EQ(pin, &netlist.instanceTerm(first_pin));
  EXPECT_EQ(pin, netlist.findInstanceTermData(first, "A"));
  EXPECT_EQ(pin->instance, first);
  EXPECT_EQ(pin->master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(first_pin).instance, first);
  EXPECT_EQ(netlist.instanceTerm(first_pin).master_term, input_term);
  registry.emplace<InstanceTermTestMarker>(first_pin.entity(), InstanceTermTestMarker{.value = 7});
  EXPECT_EQ(registry.get<const InstanceTermTestMarker>(first_pin.entity()).value, 7);

  const auto survivor = netlist.createInstance(createInstance("survivor"));
  const auto survivor_pin = netlist.findInstanceTerm(survivor, "A");
  const auto signal = netlist.createNet(DesignNet{.name = "survivor_signal"});
  netlist.connect(survivor_pin, signal);
  ASSERT_TRUE(netlist.destroyInstance(first));
  EXPECT_FALSE(netlist.contains(first_pin));
  EXPECT_FALSE(registry.valid(first_pin.entity()));
  EXPECT_FALSE(registry.all_of<DesignInstanceTerm>(first_pin.entity()));
  EXPECT_FALSE(registry.all_of<InstanceTermTestMarker>(first_pin.entity()));
  EXPECT_THROW((void) netlist.instanceTerm(first_pin), std::out_of_range);
  EXPECT_TRUE(netlist.contains(survivor_pin));
  EXPECT_EQ(netlist.findInstanceTerm(survivor, "A"), survivor_pin);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).instance, survivor);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).net, signal);
  ASSERT_EQ(netlist.instanceTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), survivor_pin);
  const auto replacement = netlist.createInstance(createInstance("replacement"));
  const auto replacement_pin = netlist.findInstanceTerm(replacement, "A");
  EXPECT_NE(first_pin, replacement_pin);
  const auto replacement_terms = netlist.instanceTerms(replacement);
  const auto reused_slot = std::find_if(replacement_terms.begin(), replacement_terms.end(), [first_pin](const auto id) {
    return entt::to_entity(id.entity()) == entt::to_entity(first_pin.entity());
  });
  ASSERT_NE(reused_slot, replacement_terms.end());
  EXPECT_NE(*reused_slot, first_pin);
  EXPECT_FALSE(registry.valid(first_pin.entity()));
  EXPECT_FALSE(registry.all_of<DesignInstanceTerm>(first_pin.entity()));

  netlist.rebuildNameIndexes();
  netlist.validateRestoredInstanceTerms();
  EXPECT_FALSE(netlist.contains(first_pin));
  EXPECT_EQ(netlist.findInstanceTerm(survivor, "A"), survivor_pin);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).instance, survivor);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).net, signal);
  ASSERT_EQ(netlist.instanceTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), survivor_pin);
  EXPECT_EQ(netlist.instanceTermCount(), 4u);
}

TEST_F(DesignStorageTest, ExposesInstanceTermsThroughRegistryViewsWithOptionalComponents)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto second = netlist.createInstance(createInstance("second"));
  const auto first_input = netlist.findInstanceTerm(first, "A");
  const auto first_output = netlist.findInstanceTerm(first, "Y");
  const auto second_input = netlist.findInstanceTerm(second, "A");
  const auto second_output = netlist.findInstanceTerm(second, "Y");
  registry.emplace<InstanceTermTestMarker>(second_input.entity(), InstanceTermTestMarker{.value = 23});

  std::vector<DesignInstanceTermId> all_terms;
  const auto all_terms_view = registry.view<const DesignInstanceTerm>();
  for (const auto entity : all_terms_view) {
    const DesignInstanceTermId id{entity};
    all_terms.push_back(id);
    EXPECT_EQ(&registry.get<const DesignInstanceTerm>(entity), &netlist.instanceTerm(id));
  }
  EXPECT_EQ(all_terms.size(), 4u);
  for (const auto id : std::array{first_input, first_output, second_input, second_output}) {
    EXPECT_NE(std::find(all_terms.begin(), all_terms.end(), id), all_terms.end());
  }

  std::vector<DesignInstanceTermId> marked_terms;
  const auto marked_terms_view = registry.view<const DesignInstanceTerm, const InstanceTermTestMarker>();
  for (const auto entity : marked_terms_view) {
    marked_terms.emplace_back(entity);
    EXPECT_EQ(registry.get<const InstanceTermTestMarker>(entity).value, 23);
  }
  EXPECT_EQ(marked_terms, (std::vector<DesignInstanceTermId>{second_input}));
}

TEST_F(DesignStorageTest, RollsBackIndependentTermsWhenMasterHasDuplicateTermName)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  auto& malformed_master = library.libraryRegistry().registry().get<LibraryCellMaster>(master.entity());
  malformed_master.terms.push_back(input_term);
  const auto term_count = [&registry] {
    std::size_t count = 0;
    for (const auto entity : registry.view<const DesignInstanceTerm>()) {
      static_cast<void>(entity);
      ++count;
    }
    return count;
  };

  EXPECT_EQ(term_count(), 0u);
  EXPECT_THROW((void) netlist.createInstance(createInstance("malformed")), std::logic_error);
  EXPECT_EQ(term_count(), 0u);
  EXPECT_EQ(netlist.instanceCount(), 0u);
  EXPECT_FALSE(netlist.findInstance("malformed"));
  EXPECT_NO_THROW(netlist.rebuildNameIndexes());
}

TEST_F(DesignStorageTest, KeepsDefQuotingOnlyWhileTheImportedNameIsUnchanged)
{
  auto& netlist = design.netlistStorage();
  auto source = createInstance(R"(rf\[0\]_reg)");
  source.flags = DesignInstanceFlag::kDefNameEscapes;
  const auto instance = netlist.createInstance(source);

  auto moved = createInstance(source.name);
  moved.origin = {30, 40};
  netlist.updateInstance(instance, moved);
  EXPECT_EQ(netlist.instance(instance).flags & DesignInstanceFlag::kDefNameEscapes, DesignInstanceFlag::kDefNameEscapes);

  auto renamed = netlist.instance(instance);
  renamed.name = R"(literal\[1\]_name)";
  netlist.updateInstance(instance, renamed);
  EXPECT_EQ(netlist.instance(instance).flags & DesignInstanceFlag::kDefNameEscapes, 0u);
}

TEST_F(DesignStorageTest, RejectsBrokenNetlistReferencesAndManagedFieldUpdates)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto net = netlist.createNet(DesignNet{.name = "n1"});

  EXPECT_THROW((void) netlist.createInstance(createInstance("u1")), std::invalid_argument);
  EXPECT_THROW((void) netlist.createNet(DesignNet{.name = "n1"}), std::invalid_argument);

  auto replacement = createInstance("u1_new");
  const auto other_master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "BUF"});
  replacement.master = other_master;
  EXPECT_THROW(netlist.updateInstance(instance, replacement), std::invalid_argument);

  replacement.master = master;
  netlist.updateInstance(instance, replacement);
  EXPECT_EQ(netlist.findInstance("u1"), DesignInstanceId{});
  EXPECT_EQ(netlist.findInstance("u1_new"), instance);
  EXPECT_TRUE(netlist.findInstanceTerm(instance, "A"));

  EXPECT_TRUE(netlist.destroyNet(net));
  EXPECT_TRUE(netlist.destroyInstance(instance));
}

TEST_F(DesignStorageTest, FindsInstancePinsByIndexedMasterTermNameAfterMasterTermFinalization)
{
  auto& netlist = design.netlistStorage();
  library.masterTermStorage().updateMasterTerm(
      output_term, LibraryMasterTerm{.name = "Z", .direction = LibraryMasterTermDirection::kOutput});
  const auto instance = netlist.createInstance(createInstance("u1"));

  const auto a = netlist.findInstanceTerm(instance, input_term);
  ASSERT_TRUE(a);
  EXPECT_EQ(netlist.instanceTerm(a).master_term, input_term);
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "Y"));
  const auto z = netlist.findInstanceTerm(instance, "Z");
  ASSERT_TRUE(z);
  EXPECT_EQ(netlist.instanceTerm(z).master_term, output_term);
}

TEST_F(DesignStorageTest, UsesRenamedMasterTermWithoutMovingInstancePin)
{
  auto& netlist = design.netlistStorage();
  const auto& registry = design.designRegistry().registry();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto& initial_terms = registry.get<const DesignInstanceTerms>(instance.entity());
  ASSERT_EQ(initial_terms.values.size(), 2u);
  const auto output_pin = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(output_pin);
  const auto* const original_term = &registry.get<const DesignInstanceTerm>(output_pin.entity());

  library.masterTermStorage().updateMasterTerm(
      output_term, LibraryMasterTerm{.name = "Z", .direction = LibraryMasterTermDirection::kOutput});
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "Y"));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Z"), output_pin);
  netlist.validateRestoredInstanceTerms();
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(output_pin.entity()), original_term);
  EXPECT_EQ(netlist.findInstanceTermData(instance, "Z"), &netlist.instanceTerm(output_pin));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Z"), output_pin);
}

TEST_F(DesignStorageTest, IgnoresDeletedAndReusedMasterTermHandles)
{
  auto& netlist = design.netlistStorage();
  auto& master_terms = library.masterTermStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto old_input = netlist.findInstanceTerm(instance, "A");
  const auto output = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(old_input);
  ASSERT_TRUE(output);
  ASSERT_TRUE(master_terms.destroyMasterTerm(input_term));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, input_term));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Y"), output);
  EXPECT_EQ(netlist.instanceTerm(old_input).master_term, input_term);
  const auto new_input = master_terms.createMasterTerm(master, {.name = "A"});
  EXPECT_NE(new_input, input_term);
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, new_input));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Y"), output);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_TRUE(netlist.destroyInstance(instance));
  EXPECT_EQ(netlist.instanceTermCount(), 0u);
}

TEST_F(DesignStorageTest, FindsPinOrdinalsAfterMasterTermsAreFinalized)
{
  auto& netlist = design.netlistStorage();
  auto& terms = library.masterTermStorage();
  const auto added = terms.createMasterTerm(
      master, LibraryMasterTerm{.name = "NEW", .direction = LibraryMasterTermDirection::kInput});
  ASSERT_TRUE(terms.destroyMasterTerm(input_term));
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto output_pin = netlist.findInstanceTerm(instance, "Y");
  const auto added_pin = netlist.findInstanceTerm(instance, "NEW");
  ASSERT_TRUE(output_pin);
  ASSERT_TRUE(added_pin);
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "MISSING"));
  EXPECT_EQ(netlist.instanceTerm(output_pin).master_term, output_term);
  EXPECT_EQ(netlist.instanceTerm(added_pin).master_term, added);
  ASSERT_EQ(netlist.instanceTerms(instance).size(), 2u);
  EXPECT_EQ(netlist.instanceTerms(instance)[0], output_pin);
  EXPECT_EQ(netlist.instanceTerms(instance)[1], added_pin);
}

TEST_F(DesignStorageTest, ReturnsNoPinForMasterWithoutTerms)
{
  auto& netlist = design.netlistStorage();
  const auto empty_master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "EMPTY"});
  const auto instance = netlist.createInstance(DesignInstance{.name = "empty", .master = empty_master});
  EXPECT_TRUE(netlist.instanceTerms(instance).empty());
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
}

TEST_F(DesignStorageTest, KeepsInstancePinPointersAndRelationsAcrossOtherInstanceDeletionAndUpdate)
{
  auto& netlist = design.netlistStorage();
  const auto& registry = design.designRegistry().registry();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto second = netlist.createInstance(createInstance("second"));
  const auto pin = netlist.findInstanceTerm(second, "A");
  const auto net = netlist.createNet(DesignNet{.name = "n1"});
  ASSERT_TRUE(pin);
  netlist.connect(pin, net);
  const auto* cached_pin = netlist.findInstanceTermData(second, "A");
  ASSERT_NE(cached_pin, nullptr);
  const auto* const registry_pin = &registry.get<const DesignInstanceTerm>(pin.entity());
  EXPECT_EQ(cached_pin, &netlist.instanceTerm(pin));
  EXPECT_EQ(cached_pin, registry_pin);
  EXPECT_EQ(netlist.instanceTerm(pin).instance, second);
  EXPECT_EQ(netlist.instanceTerm(pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(pin).net, net);
  EXPECT_EQ(netlist.findInstanceTerm(second, "A"), pin);

  ASSERT_TRUE(netlist.destroyInstance(first));
  EXPECT_EQ(netlist.instanceCount(), 1u);
  EXPECT_EQ(netlist.findInstanceTerm(second, "A"), pin);
  EXPECT_EQ(&netlist.instanceTerm(pin), cached_pin);
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(pin.entity()), registry_pin);
  EXPECT_EQ(netlist.instanceTerm(pin).instance, second);
  EXPECT_EQ(netlist.instanceTerm(pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(pin).net, net);
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), pin);

  netlist.updateInstance(second, createInstance("second_renamed"));
  EXPECT_EQ(netlist.findInstance("second_renamed"), second);
  EXPECT_EQ(netlist.findInstanceTerm(second, "A"), pin);
  EXPECT_EQ(&netlist.instanceTerm(pin), cached_pin);
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(pin.entity()), registry_pin);
  EXPECT_EQ(netlist.instanceTerm(pin).instance, second);
  EXPECT_EQ(netlist.instanceTerm(pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(pin).net, net);
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), pin);
}

TEST_F(DesignStorageTest, FindsInstancePinsAfterRemovingMasterTermBeforeInstanceCreation)
{
  auto& netlist = design.netlistStorage();
  ASSERT_TRUE(library.masterTermStorage().destroyMasterTerm(input_term));
  const auto instance = netlist.createInstance(createInstance("u1"));

  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  const auto y = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(y);
  EXPECT_EQ(netlist.instanceTerm(y).master_term, output_term);
}

TEST_F(DesignStorageTest, RejectsInvalidNetlistEnums)
{
  auto& netlist = design.netlistStorage();

  auto instance = createInstance("u1");
  instance.placement_status = static_cast<DesignPlacementStatus>(255);
  EXPECT_THROW((void) netlist.createInstance(instance), std::invalid_argument);

  auto io = DesignBlockTerm{.name = "IN"};
  io.direction = static_cast<DesignBlockTermDirection>(255);
  EXPECT_THROW((void) netlist.createBlockTerm(io), std::invalid_argument);

  auto net = DesignNet{.name = "n1"};
  net.source = static_cast<DesignNetSource>(255);
  EXPECT_THROW((void) netlist.createNet(net), std::invalid_argument);
}

TEST_F(DesignStorageTest, StoresComponentConstraintsAndNetNonDefaultRule)
{
  auto& constraints = design.constraintStorage();
  const auto region = constraints.createRegion(
      DesignRegion{.name = "FENCE", .type = DesignRegionType::kFence, .rectangles = {{0, 0, 1000, 1000}}});

  auto named = createInstance("named");
  named.flags
      = DesignInstanceFlag::kHasRegion | DesignInstanceFlag::kHasHalo | DesignInstanceFlag::kHaloSoft | DesignInstanceFlag::kHasRouteHalo;
  named.region = region;
  named.halo = DesignInstanceHalo{.left = 10, .bottom = 20, .right = 30, .top = 40};
  named.route_halo = DesignInstanceRouteHalo{.distance = 50, .min_layer = routing_layer, .max_layer = routing_layer};
  const auto named_id = design.netlistStorage().createInstance(named);

  auto bounded = createInstance("bounded");
  bounded.flags = DesignInstanceFlag::kHasRegionBounds;
  const std::array<Rect, 2> region_bounds{{{100, 200, 300, 400}, {500, 600, 700, 800}}};
  const auto bounded_id = design.netlistStorage().createInstance(bounded, region_bounds);

  const auto net = design.netlistStorage().createNet(
      DesignNet{.name = "wide_net", .flags = DesignNetFlag::kHasNonDefaultRule, .non_default_rule = non_default_rule});

  const auto& stored_named = design.netlistStorage().instance(named_id);
  EXPECT_EQ(stored_named.region, region);
  EXPECT_EQ(stored_named.halo.left, 10);
  EXPECT_EQ(stored_named.route_halo.distance, 50);
  const auto stored_bounds = design.netlistStorage().instance(bounded_id).region_bounds;
  ASSERT_EQ(stored_bounds.size(), 2u);
  EXPECT_EQ(stored_bounds, (std::vector<Rect>{region_bounds.begin(), region_bounds.end()}));
  EXPECT_EQ(design.netlistStorage().net(net).non_default_rule, non_default_rule);
  EXPECT_FALSE(constraints.destroyRegion(region));

  EXPECT_TRUE(design.netlistStorage().destroyNet(net));
  EXPECT_TRUE(design.netlistStorage().destroyInstance(named_id));
  EXPECT_TRUE(design.netlistStorage().destroyInstance(bounded_id));
  EXPECT_FALSE(design.netlistStorage().contains(bounded_id));
  EXPECT_TRUE(constraints.destroyRegion(region));
}

TEST_F(DesignStorageTest, PreservesZeroDistanceRouteHaloAndRejectsNegativeDistance)
{
  auto instance = createInstance("zero_route_halo");
  instance.flags = DesignInstanceFlag::kHasRouteHalo;
  instance.route_halo = {.distance = 0, .min_layer = routing_layer, .max_layer = routing_layer};
  const auto id = design.netlistStorage().createInstance(instance);
  const auto& stored = design.netlistStorage().instance(id);
  EXPECT_NE(stored.flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(stored.route_halo.distance, 0);
  EXPECT_EQ(stored.route_halo.min_layer, routing_layer);
  EXPECT_EQ(stored.route_halo.max_layer, routing_layer);

  instance.name = "negative_route_halo";
  instance.route_halo.distance = -1;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);
}

TEST_F(DesignStorageTest, InlineRegionValuesSurviveMetadataUpdatesAndRejectInvalidReplacement)
{
  auto& netlist = design.netlistStorage();
  auto instance = createInstance("bounded_values");
  instance.flags = DesignInstanceFlag::kHasRegionBounds;
  instance.region_bounds = {{100, 200, 300, 400}, {500, 600, 700, 800}};
  const auto bounds = instance.region_bounds;
  const auto id = netlist.createInstance(instance);

  auto metadata = createInstance("bounded_renamed");
  metadata.origin = {70, 80};
  netlist.updateInstance(id, metadata);
  EXPECT_EQ(netlist.instance(id).name, "bounded_renamed");
  EXPECT_EQ(netlist.instance(id).origin, (Point{70, 80}));
  EXPECT_EQ(netlist.instance(id).region_bounds, bounds);
  EXPECT_NE(netlist.instance(id).flags & DesignInstanceFlag::kHasRegionBounds, 0u);

  auto invalid = netlist.instance(id);
  invalid.name = "rejected";
  invalid.region_bounds = {{100, 200, 100, 400}};
  const auto epoch = design.routingStorage().geometryEpoch();
  EXPECT_THROW(netlist.updateInstance(id, invalid), std::invalid_argument);
  EXPECT_FALSE(netlist.findInstance("rejected"));
  EXPECT_EQ(netlist.findInstance("bounded_renamed"), id);
  EXPECT_EQ(netlist.instance(id).region_bounds, bounds);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, RejectsInconsistentComponentConstraintAndNetNdrFields)
{
  auto instance = createInstance("u1");
  instance.flags = DesignInstanceFlag::kHaloSoft;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);

  instance = createInstance("u2");
  instance.flags = DesignInstanceFlag::kHasRegionBounds;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);

  instance = createInstance("u3");
  instance.flags = DesignInstanceFlag::kHasRouteHalo;
  instance.route_halo.distance = 10;
  instance.route_halo.min_layer = routing_layer;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);

  EXPECT_THROW((void) design.netlistStorage().createNet(DesignNet{.name = "broken", .flags = DesignNetFlag::kHasNonDefaultRule}),
               std::invalid_argument);
}

TEST_F(DesignStorageTest, StoresAndValidatesOptionalNetOptions)
{
  auto& netlist = design.netlistStorage();
  const auto regular = netlist.createNet(DesignNet{.name = "signal"});
  const auto special = netlist.createSpecialNet(DesignNet{.name = "VDD"});

  netlist.setNetOptions(regular,
                        DesignNetOptions{.flags = DesignNetOptionsFlag::kHasOriginal | DesignNetOptionsFlag::kHasPattern
                                                  | DesignNetOptionsFlag::kHasEstimatedCapacitance | DesignNetOptionsFlag::kHasFrequency
                                                  | DesignNetOptionsFlag::kHasXTalk | DesignNetOptionsFlag::kHasStyle,
                                         .original = "source_signal",
                                         .pattern = DesignNetPattern::kSteiner,
                                         .estimated_capacitance = 1.25,
                                         .frequency = 2.5,
                                         .xtalk = 4,
                                         .style = 0});
  netlist.setNetOptions(
      special,
      DesignNetOptions{
          .flags = DesignNetOptionsFlag::kHasVoltage,
          .voltage = 900,
          .spacing_rules
          = {{.layer = routing_layer, .spacing = 12, .flags = DesignNetSpacingRuleFlag::kHasRange, .range_left = 20, .range_right = 40}}});

  const auto* regular_options = netlist.netOptions(regular);
  ASSERT_NE(regular_options, nullptr);
  EXPECT_EQ(regular_options->pattern, DesignNetPattern::kSteiner);
  EXPECT_EQ(regular_options->style, 0);
  const auto* special_options = netlist.netOptions(special);
  ASSERT_NE(special_options, nullptr);
  EXPECT_EQ(special_options->voltage, 900);
  ASSERT_EQ(special_options->spacing_rules.size(), 1u);
  EXPECT_EQ(special_options->spacing_rules[0].range_right, 40);

  EXPECT_THROW(netlist.setNetOptions(regular, DesignNetOptions{.flags = DesignNetOptionsFlag::kHasVoltage, .voltage = 900}),
               std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(special, DesignNetOptions{.flags = DesignNetOptionsFlag::kHasXTalk, .xtalk = 1}),
               std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(special, DesignNetOptions{.spacing_rules = {{.layer = routing_layer,
                                                                                  .spacing = 10,
                                                                                  .flags = DesignNetSpacingRuleFlag::kHasRange,
                                                                                  .range_left = 40,
                                                                                  .range_right = 20}}}),
               std::invalid_argument);

  EXPECT_TRUE(netlist.destroyNet(regular));
  EXPECT_TRUE(netlist.destroyNet(special));
}

TEST_F(DesignStorageTest, StoresNetAliasesAsOptionalRawProvenance)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = netlist.createNet(DesignNet{.name = "canonical"});
  const std::vector<std::string> names{R"(\rtl_alias[0])", "canonical", R"(\rtl_alias[0])", ""};

  EXPECT_EQ(netlist.netAliases(net), nullptr);
  netlist.setNetAliases(net, DesignNetAliases{.names = names});
  const auto* aliases = netlist.netAliases(net);
  ASSERT_NE(aliases, nullptr);
  EXPECT_EQ(aliases->names, names);
  EXPECT_FALSE(netlist.findNet(R"(\rtl_alias[0])"));

  auto renamed = netlist.net(net);
  renamed.name = "canonical_renamed";
  netlist.updateNet(net, std::move(renamed));
  EXPECT_EQ(netlist.findNet("canonical_renamed"), net);
  ASSERT_NE(netlist.netAliases(net), nullptr);
  EXPECT_EQ(netlist.netAliases(net)->names, names);

  netlist.setNetAliases(net, {});
  EXPECT_EQ(netlist.netAliases(net), nullptr);
  netlist.setNetAliases(net, DesignNetAliases{.names = names});
  EXPECT_TRUE(netlist.destroyNet(net));
  EXPECT_FALSE(registry.all_of<DesignNetAliases>(net.entity()));
}

}  // namespace
}  // namespace eccdb
