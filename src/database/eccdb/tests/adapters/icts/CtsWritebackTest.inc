// SPDX-License-Identifier: MulanPSL-2.0
// Included inside the test namespace to share the native design fixture.

TEST_F(NativeCtsEccdbAdapterTest, WritesBufferOrientationAndRejectsUncertifiedMoves)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_mirror");
  ASSERT_NE(clock, nullptr);
  local.findInst("cts_mirror")->set_orientation(::icts::CellOrientation::kFS);
  auto& edits = const_cast<::icts::PreexistingClockEdits&>(local.preexisting_clock_edits());
  edits.inst_edits.emplace("unrelated", ::icts::PreexistingInstEdit{.inst_name = "unrelated",
                                                                    .original_master = "DFF_X1",
                                                                    .new_master = "DFF_X1",
                                                                    .original_location = {900, 100},
                                                                    .new_location = {950, 100},
                                                                    .original_orientation = ::icts::CellOrientation::kN,
                                                                    .new_orientation = ::icts::CellOrientation::kN,
                                                                    .placement_only = true});
  auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "clock_source_edit_manifest_conflict");
  EXPECT_EQ(design.netlistStorage().instance(unrelated_instance).origin, (Point{900, 100}));
  EXPECT_FALSE(design.netlistStorage().findInstance("cts_mirror"));
  edits.inst_edits.clear();
  result = wrapper.writeClocksDetailed(local, {clock});
  ASSERT_TRUE(result.success) << result.reason;
  const auto id = design.netlistStorage().findInstance("cts_mirror");
  ASSERT_TRUE(id);
  EXPECT_EQ(design.netlistStorage().instance(id).orientation, DesignOrientation::kFS);
}

TEST_F(NativeCtsEccdbAdapterTest, DeniesIrreversibleRetirementsAndStaleGateReceiptsBeforeCreatingCells)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_keep");
  ASSERT_NE(clock, nullptr);
  auto& edits = const_cast<::icts::PreexistingClockEdits&>(local.preexisting_clock_edits());
  edits.absorbed_preexisting_net_names.insert("data_keep");
  auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "unsupported_cts_absorption:0:1");
  edits.absorbed_preexisting_net_names.clear();
  edits.absorbed_insts.emplace("unrelated", ::icts::AbsorbedPreexistingInst{.inst_name = "unrelated"});
  result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "unsupported_cts_absorption:1:0");
  edits.absorbed_insts.clear();
  edits.gate_resizes.push_back({.gate = "sink_one", .resized_instances = {"sink_one"}, .moved_neighbors = {"unrelated"}});
  result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "clock_source_edit_manifest_conflict");
  EXPECT_FALSE(design.netlistStorage().findInstance("cts_keep"));
  EXPECT_EQ(design.netlistStorage().instanceTerm(unrelated_data).net, unrelated_net);
  EXPECT_EQ(design.netlistStorage().instanceTerm(sink_one_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, SignalTrunkReplacementChecksTopologyObstaclesAndPreservesOldWiresOnFailure)
{
  auto& db = design.netlistStorage();
  const auto layer = technology.findLayer("M1");
  const TechRoutingLayerId m1{layer.entity()};
  const auto term = db.instanceTerm(sink_one_clock).master_term;
  ASSERT_TRUE(
      library.masterPortStorage().createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{0, 0, 20, 20}}}}}}));
  ASSERT_TRUE(db.createBlockPin(clock_port, {.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                                             .placement_status = DesignPlacementStatus::kFixed,
                                             .origin = {0, 100},
                                             .orientation = DesignOrientation::kN,
                                             .rectangles = {{.layer = layer, .rectangle = {0, 0, 20, 20}}}}));
  auto source = makeSource();
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  const auto data = makeClockData();
  const auto trace = wrapper.traceSdcClocks({.clock_data = &data, .max_fanout = 32U});
  ASSERT_TRUE(trace.ok());
  ::icts::Design local;
  ASSERT_TRUE(wrapper.readTraceClockTargets(local, trace.output.clock_targets));
  const auto trunk = db.createSpecialNet({.name = "clk_src", .use = DesignSignalUse::kClock});
  auto& routing = design.routingStorage();
  const auto fixed = routing.createWire({.net = trunk, .status = DesignWireStatus::kFixed});
  const auto old = routing.createWire({.net = source_net, .status = DesignWireStatus::kRouted});
  ASSERT_TRUE(routing.createShape(fixed,
                                  {.layer = m1,
                                   .flags = DesignWirePathFlag::kHasWidth,
                                   .geometry = DesignRouteSegment{.begin = {.position = {0, 110}}, .end = {.position = {130, 110}}}},
                                  DesignRouteShapeAttributes{.width = 100}));
  ASSERT_TRUE(routing.createShape(
      old, {.layer = m1, .geometry = DesignRouteSegment{.begin = {.position = {130, 110}}, .end = {.position = {200, 110}}}}));
  ASSERT_TRUE(source->hasSignalTrunk("clk_src"));
  ASSERT_FALSE(source->isPreexistingRoutedNet("clk_src"));
  ::icts::ClockWireTechnology stack{.dbu_per_um = 1000, .layers = {{.name = "M1", .width_dbu = 100, .spacing_dbu = 25}}};
  ::icts::FastStaParasiticNetFact route{
      .net_name = "clk_src",
      .nodes = {{.location = {130, 110}, .routing_layer = 0}, {.location = {700, 111}, .routing_layer = 0}},
      .edges = {{.source_node_index = 0, .target_node_index = 1}}};
  const auto write = [&] { return wrapper.writeClocksDetailed(local, local.get_clocks(), &stack, std::span{&route, 1U}); };
  auto result = write();
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "invalid_layered_clock_route");
  route.nodes[1].location = {400, 110};
  result = write();
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "disconnected_layered_clock_route");
  EXPECT_TRUE(result.idb_clock_tree_restored);
  route.nodes[1].location = {860, 110};
  result = write();
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "conflicting_layered_clock_route");
  EXPECT_TRUE(result.idb_clock_tree_restored);
  EXPECT_TRUE(routing.contains(old));
  EXPECT_TRUE(routing.contains(fixed));
  EXPECT_EQ(db.instanceTerm(sink_one_clock).net, source_net);
  EXPECT_EQ(db.instanceTerm(sink_two_clock).net, source_net);
  route.nodes[1].location = {710, 110};
  stack.dbu_per_um = 2000;
  EXPECT_EQ(write().reason, "invalid_layered_clock_route");
  stack.dbu_per_um = 1000;
  stack.layers.front().width_dbu = 80;
  EXPECT_EQ(write().reason, "invalid_layered_clock_route");
  stack.layers.front().width_dbu = 100;
  std::vector<::icts::FastStaParasiticNetFact> shared{route, route};
  const auto write_shared = [&] { return wrapper.writeClocksDetailed(local, local.get_clocks(), &stack, shared); };
  shared[1].nodes.back().location = {720, 110};
  EXPECT_EQ(write_shared().reason, "invalid_layered_clock_route");
  shared[1] = route;
  shared[1].edges.front().resistance_ohm = 0.5;

  auto& constraints = design.constraintStorage();
  const auto blocked = constraints.createBlockage({.kind = DesignBlockageKind::kRouting,
                                                   .flags = DesignBlockageFlag::kHasLayer,
                                                   .layer = TechLayerId{m1.entity()},
                                                   .geometry = {.rects = {{400, 105, 420, 125}}}});
  ASSERT_TRUE(blocked);
  result = write_shared();
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "conflicting_layered_clock_route");
  EXPECT_TRUE(result.idb_clock_tree_restored);
  ASSERT_TRUE(constraints.destroyBlockage(blocked));

  // With no spacing in the snapshot, the layer's native minimum still
  // forbids a gap of 24 DBU. The exact minimum of 25 DBU remains legal.
  ASSERT_TRUE(technology.routingLayerStorage().addSpacingRule(m1, {.min_spacing = 25}));
  stack.layers.front().spacing_dbu.reset();
  const auto nearby = constraints.createBlockage({.kind = DesignBlockageKind::kRouting,
                                                  .flags = DesignBlockageFlag::kHasLayer,
                                                  .layer = TechLayerId{m1.entity()},
                                                  .geometry = {.rects = {{400, 184, 420, 190}}}});
  ASSERT_TRUE(nearby);
  EXPECT_EQ(write().reason, "conflicting_layered_clock_route");
  ASSERT_TRUE(constraints.destroyBlockage(nearby));
  ASSERT_TRUE(constraints.createBlockage({.kind = DesignBlockageKind::kRouting,
                                          .flags = DesignBlockageFlag::kHasLayer,
                                          .layer = TechLayerId{m1.entity()},
                                          .geometry = {.rects = {{400, 185, 420, 190}}}}));
  library.cellMasterStorage().setObs(buffer_master, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{30, 5, 50, 25}}}}}});
  EXPECT_EQ(write().reason, "conflicting_layered_clock_route");
  library.cellMasterStorage().clearObs(buffer_master);
  EXPECT_TRUE(routing.contains(old));
  EXPECT_TRUE(routing.contains(fixed));

  // A preexisting shape close to the original trunk is outside the changed
  // branch. Unplaced ports have no physical metal at the database origin.
  ASSERT_TRUE(constraints.createBlockage({.kind = DesignBlockageKind::kRouting,
                                          .flags = DesignBlockageFlag::kHasLayer,
                                          .layer = TechLayerId{m1.entity()},
                                          .geometry = {.rects = {{10, 165, 20, 175}}}}));
  const auto unplaced = db.createBlockTerm({.name = "unplaced", .direction = DesignBlockTermDirection::kInput});
  ASSERT_TRUE(db.createBlockPin(
      unplaced, {.flags = DesignBlockPinFlag::kExplicit, .rectangles = {{.layer = layer, .rectangle = {300, 100, 320, 120}}}}));
  ASSERT_EQ(db.blockPins(clock_port).size(), 1U);
  const auto input = db.blockPins(clock_port).front();
  const auto placed = db.blockPin(input);
  db.updateBlockPin(input, {.flags = DesignBlockPinFlag::kExplicit, .rectangles = {{.layer = layer, .rectangle = {0, 100, 20, 120}}}});
  EXPECT_EQ(write().reason, "disconnected_layered_clock_route");
  db.updateBlockPin(input, placed);

  // Layered CTS selected the technology via. A same-named local via must
  // neither override this choice nor make publication ambiguous.
  const auto cut = technology.findLayer("VIA0");
  const auto top = technology.findLayer("M2");
  const auto tech_via = technology.viaMasterStorage().createFixedViaMaster({.name = "V12", .flags = TechViaMasterFlag::kDefault},
                                                                           {.bottom_layer = m1,
                                                                            .bottom_geometry = {.rects = {{-5, -5, 5, 5}}},
                                                                            .cut_layer = TechCutLayerId{cut.entity()},
                                                                            .cut_geometry = {.rects = {{-2, -2, 2, 2}}},
                                                                            .top_layer = TechRoutingLayerId{top.entity()},
                                                                            .top_geometry = {.rects = {{-6, -6, 6, 6}}}});
  ASSERT_TRUE(tech_via);
  ASSERT_TRUE(routing.createVia({.name = "V12", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}}));
  stack.layers.push_back({.name = "M2", .width_dbu = 100});
  stack.vias.push_back(::icts::ClockWireVia{.name = "V12"});
  for (auto& fact : shared) {
    fact.nodes.push_back({.location = {710, 110}, .routing_layer = 1});
    fact.edges.push_back({.source_node_index = 1, .target_node_index = 2});
  }
  ASSERT_TRUE(technology.cutLayerStorage().addSpacingRule(TechCutLayerId{cut.entity()}, {.spacing = 10}));
  auto too_close = shared.front();
  too_close.nodes.push_back({.location = {720, 110}, .routing_layer = 0});
  too_close.nodes.push_back({.location = {720, 110}, .routing_layer = 1});
  too_close.edges.push_back({.source_node_index = 1, .target_node_index = 3});
  too_close.edges.push_back({.source_node_index = 3, .target_node_index = 4});
  result = wrapper.writeClocksDetailed(local, local.get_clocks(), &stack, std::span{&too_close, 1U});
  EXPECT_EQ(result.reason, "conflicting_layered_clock_route");
  EXPECT_TRUE(result.idb_clock_tree_restored);
  EXPECT_TRUE(routing.contains(old));

  result = write_shared();
  ASSERT_TRUE(result.success) << result.reason;
  EXPECT_FALSE(routing.contains(old));
  EXPECT_TRUE(routing.contains(fixed));
  EXPECT_EQ(routing.wireIds(source_net).size(), 1U);
  EXPECT_EQ(routing.wireIds(trunk).size(), 1U);
  size_t vias = 0;
  routing.forEachNetWireShape(source_net, [&](auto, const auto&, auto, const auto& shape, const auto*) {
    if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      ++vias;
      EXPECT_EQ(via->via.tech_via, tech_via);
      EXPECT_FALSE(via->via.design_via);
    }
  });
  EXPECT_EQ(vias, 1U);
}

TEST_F(NativeCtsEccdbAdapterTest, DisconnectedBranchRollsBackInsertedInstanceNetPinsAndSupplies)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_unconnected");
  ASSERT_NE(clock, nullptr);
  auto& db = design.netlistStorage();
  const auto trunk = db.createSpecialNet({.name = "clk_src", .use = DesignSignalUse::kClock});
  auto& routing = design.routingStorage();
  const auto wire = routing.createWire({.net = trunk, .status = DesignWireStatus::kFixed});
  const TechRoutingLayerId layer{technology.findLayer("M1").entity()};
  ASSERT_TRUE(routing.createShape(wire,
                                  {.layer = layer,
                                   .flags = DesignWirePathFlag::kHasWidth,
                                   .geometry = DesignRouteSegment{.begin = {.position = {0, 100}}, .end = {.position = {100, 100}}}},
                                  DesignRouteShapeAttributes{.width = 100}));
  ::icts::ClockWireTechnology stack{.dbu_per_um = 1000, .layers = {{.name = "M1", .width_dbu = 100}}};
  const ::icts::FastStaParasiticNetFact route{
      .net_name = "clk_src",
      .nodes = {{.location = {100, 100}, .routing_layer = 0}, {.location = {200, 100}, .routing_layer = 0}},
      .edges = {{.source_node_index = 0, .target_node_index = 1}}};
  const auto result = wrapper.writeClocksDetailed(local, {clock}, &stack, std::span{&route, 1U});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "disconnected_layered_clock_route");
  EXPECT_TRUE(result.idb_clock_tree_restored);
  EXPECT_FALSE(db.findInstance("cts_unconnected"));
  EXPECT_FALSE(db.findRegularNet("clk_cts_unconnected"));
  EXPECT_EQ(db.instanceTerm(sink_one_clock).net, source_net);
  EXPECT_EQ(db.instanceTerm(sink_two_clock).net, source_net);
  EXPECT_EQ(db.blockTerm(clock_port).net, source_net);
  EXPECT_EQ(db.instanceTerms(power_net).size(), 1U);
  EXPECT_EQ(db.instanceTerms(ground_net).size(), 1U);
  EXPECT_TRUE(routing.contains(wire));
  EXPECT_TRUE(routing.wireIds(source_net).empty());
}

TEST_F(NativeCtsEccdbAdapterTest, CommitsBoundedRowMoveOnlyAgainstOriginalPlacementAndEveryPin)
{
  auto& db = design.netlistStorage();
  const auto ck = db.findInstanceTerm(unrelated_instance, "CK");
  db.connect(ck, unrelated_net);
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_slot");
  ASSERT_NE(clock, nullptr);
  auto constraints = makeClockData();
  constraints.edit_constraints_resolved = true;
  local.applyEditConstraints(constraints);
  auto& edits = const_cast<::icts::PreexistingClockEdits&>(local.preexisting_clock_edits());
  auto& move = edits.inst_edits["unrelated"];
  move = {.inst_name = "unrelated",
          .original_master = "DFF_X1",
          .new_master = "DFF_X1",
          .original_location = {900, 100},
          .new_location = {1100, 100},
          .original_orientation = ::icts::CellOrientation::kN,
          .new_orientation = ::icts::CellOrientation::kN,
          .placement_only = true,
          .slot_width_dbu = 100};
  ASSERT_TRUE(wrapper.captureClockResizePinBindings(move));
  ASSERT_EQ(move.resize_pin_bindings.size(), 2U);
  auto rejected = [&]() {
    const auto result = wrapper.writeClocksDetailed(local, {clock});
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.reason, "clock_source_edit_manifest_conflict");
    EXPECT_EQ(db.instance(unrelated_instance).origin, (Point{900, 100}));
    EXPECT_FALSE(db.findInstance("cts_slot"));
  };
  rejected();
  move.new_location = {1000, 100};
  move.resize_pin_bindings["D"].net = "stale";
  rejected();
  move.resize_pin_bindings["D"].net = "data_keep";
  move.original_location = {901, 100};
  rejected();
  move.original_location = {900, 100};
  const auto original = db.instance(unrelated_instance);
  auto restricted = original;
  restricted.region = design.constraintStorage().createRegion({.name = "slot_fence", .rectangles = {{900, 100, 1100, 200}}});
  restricted.flags |= DesignInstanceFlag::kHasRegion;
  db.updateInstance(unrelated_instance, restricted);
  rejected();
  db.updateInstance(unrelated_instance, original);
  rejected();  // An unassigned fence still reserves its area.
  ASSERT_TRUE(design.constraintStorage().destroyRegion(restricted.region));
  ASSERT_TRUE(design.constraintStorage().createRegion({.name = "adjacent", .rectangles = {{1200, 100, 1300, 200}}}));
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  ASSERT_TRUE(result.success) << result.reason;
  EXPECT_EQ(db.instance(unrelated_instance).origin, (Point{1000, 100}));
  EXPECT_EQ(db.instanceTerm(ck).net, unrelated_net);
  EXPECT_EQ(db.instanceTerm(unrelated_data).net, unrelated_net);
  EXPECT_TRUE(db.findInstance("cts_slot"));
}

TEST_F(NativeCtsEccdbAdapterTest, PreservesUntracedMuxBypassOnlyWhileOriginalPhysicalEndpointsRemain)
{
  eccdb::LibCell cell("ICG", nullptr);
  addClockGate(cell, "ALT");
  auto& store = design.netlistStorage();
  const auto gate = store.findInstance("u_top/u_clk/u_gate");
  const auto alt = store.findInstanceTerm(gate, "ALT");
  store.connect(alt, source_net);
  auto source = makeSource();
  ::icts::Design local;
  ::icts::ClockTraceClockTarget target{.clock_name = "CLK",
                                       .clock_net_name = "clk_src",
                                       .terminal_net_names = {"gated"},
                                       .propagation_steps = {{.clock_name = "CLK",
                                                              .inst_name = "u_top/u_clk/u_gate",
                                                              .input_pin_name = "CK",
                                                              .output_pin_name = "Q",
                                                              .input_net_name = "clk_src",
                                                              .output_net_name = "gated",
                                                              .kind = ::icts::ClockTracePropagationKind::kModeSelectedMux}}};
  ASSERT_TRUE(source->readTraceClockTargets(local, {target}));
  auto copy = local.clone();
  ASSERT_TRUE(copy);
  ASSERT_EQ(copy->inputNetBypass().at("clk_src").size(), 2U);
  ASSERT_EQ(copy->findPin("sink_one/CK"), nullptr);
  ASSERT_EQ(copy->findPin("u_top/u_clk/u_gate/ALT"), nullptr);
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  const auto write = wrapper.writeClocksDetailed(*copy, copy->get_clocks());
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(store.instanceTerm(alt).net, source_net);
  EXPECT_EQ(store.instanceTerm(sink_one_clock).net, source_net);
  const auto extra = store.findInstanceTerm(sink_one, "D");
  store.connect(extra, source_net);
  EXPECT_FALSE(wrapper.writeClocksDetailed(*copy, copy->get_clocks()).success);
  EXPECT_EQ(store.instanceTerm(extra).net, source_net);
  store.disconnect(extra);
  store.disconnect(alt);
  store.connect(alt, unrelated_net);
  const auto stale = wrapper.writeClocksDetailed(*copy, copy->get_clocks());
  EXPECT_FALSE(stale.success);
  EXPECT_EQ(stale.reason, "stale_cts_bypass:clk_src");
  EXPECT_EQ(store.instanceTerm(alt).net, unrelated_net);
}

TEST_F(NativeCtsEccdbAdapterTest, ContractsTracedBufferOnlyWithOriginalPinsAndEveryRetiredEndpointAccountedFor)
{
  auto& store = design.netlistStorage();
  const auto input = store.findInstanceTerm(pg_seed, "A");
  const auto output = store.findInstanceTerm(pg_seed, "Y");
  const auto child = store.createNet({.name = "child", .use = DesignSignalUse::kClock});
  const auto observer = store.createBlockTerm({.name = "observer", .direction = DesignBlockTermDirection::kOutput});
  store.connect(input, source_net);
  store.connect(output, child);
  store.disconnect(sink_two_clock);
  store.connect(sink_two_clock, child);
  store.connect(observer, child);
  eccdb::LibCell cell("BUF_X1", nullptr);
  auto port = [&](const char* name, const char* direction) {
    auto pin = std::make_unique<eccdb::LibPort>(name);
    pin->set_port_type(direction);
    pin->set_ower_cell(&cell);
    if (pin->isOutput())
      pin->set_func_expr(liberty_convert_expr(liberty_parse_expr("A")));
    cell.addLibertyPort(std::move(pin));
  };
  port("A", "input");
  port("Y", "output");
  auto source = makeSource({}, [&](const auto& name) { return name == "BUF_X1" ? &cell : nullptr; });
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  ::icts::ClockTraceClockTarget target{.clock_name = "CLK",
                                       .clock_net_name = "clk_src",
                                       .terminal_net_names = {"clk_src", "child"},
                                       .propagation_steps = {{.clock_name = "CLK",
                                                              .inst_name = "pg_seed",
                                                              .input_pin_name = "A",
                                                              .output_pin_name = "Y",
                                                              .input_net_name = "clk_src",
                                                              .output_net_name = "child",
                                                              .kind = ::icts::ClockTracePropagationKind::kBuffer}}};
  ::icts::Design local;
  const auto auxiliary = store.createNet({.name = "aux", .use = DesignSignalUse::kClock});
  const auto aux_in = store.createBlockTerm({.name = "aux_in", .direction = DesignBlockTermDirection::kInput});
  const auto aux_out = store.createBlockTerm({.name = "aux_out", .direction = DesignBlockTermDirection::kOutput});
  store.connect(aux_in, auxiliary);
  store.connect(aux_out, auxiliary);
  ASSERT_TRUE(source->readTraceClockTargets(local, {target, {.clock_name = "AUX", .clock_net_name = "aux"}}));
  auto data = makeClockData();
  data.edit_constraints_resolved = true;
  local.applyEditConstraints(data);
  auto* buffer = local.findInst("pg_seed");
  ASSERT_NE(buffer, nullptr);
  ASSERT_TRUE(buffer->is_buffer());
  ASSERT_EQ(local.inputStagePins().size(), 2);
  ASSERT_TRUE(
      local.absorbPreexistingClockBuffer(*local.findClock("CLK", "clk_src"), *buffer, *local.findNet("child"), {.input_driver_count = 1}));
  auto copy = local.clone();
  ASSERT_TRUE(copy);
  const auto write = [&] { return wrapper.writeClocksDetailed(*copy, copy->get_clocks()); };
  const auto check = [&] {
    const auto failure = write();
    EXPECT_FALSE(failure.success);
    EXPECT_EQ(failure.reason, "clock_source_edit_manifest_conflict");
    EXPECT_TRUE(store.contains(pg_seed));
    EXPECT_EQ(store.instanceTerm(input).net, source_net);
    EXPECT_EQ(store.instanceTerm(output).net, child);
    EXPECT_EQ(store.instanceTerm(pg_seed_power).special_net, power_net);
    EXPECT_EQ(store.instanceTerm(pg_seed_ground).special_net, ground_net);
    EXPECT_EQ(store.instanceTerm(sink_two_clock).net, child);
    EXPECT_EQ(store.blockTerm(observer).net, child);
  };
  // Pin type alone never authorizes detaching an unclassified SPECIALNET.
  check();
  store.updateNet(power_net, {.name = store.net(power_net).name, .use = DesignSignalUse::kPower});
  store.updateNet(ground_net, {.name = store.net(ground_net).name, .use = DesignSignalUse::kGround});
  auto& properties = design.floorplanStorage().editDefExtensions().pin_properties;
  properties.push_back({.instance = "pg_seed", .pin = "A"});
  check();
  properties.clear();
  const auto extra = store.createBlockTerm({.name = "late_observer", .direction = DesignBlockTermDirection::kOutput});
  store.connect(extra, child);
  check();
  EXPECT_EQ(store.blockTerm(extra).net, child);
  store.disconnect(extra);
  const auto late_load = store.findInstanceTerm(sink_one, "D");
  store.connect(late_load, child);
  check();
  EXPECT_EQ(store.instanceTerm(late_load).net, child);
  store.disconnect(late_load);
  const auto original = store.instance(pg_seed);
  auto fixed = original;
  fixed.placement_status = DesignPlacementStatus::kFixed;
  store.updateInstance(pg_seed, fixed);
  check();
  store.updateInstance(pg_seed, original);
  // An identically named net with the same pins is not the traced entity.
  ConnectivityService connectivity(*context);
  connectivity.renameNet(child, "saved_child");
  const auto shadow = store.createNet({.name = "child", .use = DesignSignalUse::kClock});
  const auto transfer = [&](DesignNetId net) {
    store.disconnect(output);
    store.disconnect(sink_two_clock);
    store.disconnect(observer);
    store.connect(output, net);
    store.connect(sink_two_clock, net);
    store.connect(observer, net);
  };
  transfer(shadow);
  EXPECT_EQ(write().reason, "clock_source_edit_manifest_conflict");
  EXPECT_TRUE(store.contains(pg_seed));
  EXPECT_EQ(store.instanceTerm(output).net, shadow);
  transfer(child);
  ASSERT_TRUE(store.destroyNet(shadow));
  connectivity.renameNet(child, "child");

  // The second clock fails only after endpoint transfer on the first one.
  // A failed metal check must leave the contracted stage fully reusable.
  const auto trunk = store.createSpecialNet({.name = "aux", .use = DesignSignalUse::kClock});
  auto& routing = design.routingStorage();
  const auto wire = routing.createWire({.net = trunk, .status = DesignWireStatus::kFixed});
  const TechRoutingLayerId layer{technology.findLayer("M1").entity()};
  ASSERT_TRUE(routing.createShape(wire,
                                  {.layer = layer,
                                   .flags = DesignWirePathFlag::kHasWidth,
                                   .geometry = DesignRouteSegment{.begin = {.position = {0, 100}}, .end = {.position = {100, 100}}}},
                                  DesignRouteShapeAttributes{.width = 100}));
  ::icts::ClockWireTechnology stack{.dbu_per_um = 1000, .layers = {{.name = "M1", .width_dbu = 100}}};
  const ::icts::FastStaParasiticNetFact incomplete{.net_name = "aux",
                                                   .nodes = {{{}, {6000, 100}, 0}, {{}, {6200, 100}, 0}},
                                                   .edges = {{.source_node_index = 0, .target_node_index = 1}}};
  const auto rollback = wrapper.writeClocksDetailed(*copy, copy->get_clocks(), &stack, std::span{&incomplete, 1U});
  ASSERT_FALSE(rollback.success);
  ASSERT_TRUE(rollback.idb_clock_tree_restored) << rollback.reason;
  EXPECT_EQ(rollback.reason, "disconnected_layered_clock_route");
  EXPECT_EQ(store.instanceTerm(input).net, source_net);
  EXPECT_EQ(store.instanceTerm(output).net, child);
  EXPECT_EQ(store.instanceTerm(sink_two_clock).net, child);
  EXPECT_EQ(store.blockTerm(observer).net, child);
  EXPECT_EQ(store.instanceTerm(pg_seed_power).special_net, power_net);
  EXPECT_EQ(store.instanceTerm(pg_seed_ground).special_net, ground_net);
  EXPECT_TRUE(routing.contains(wire));
  EXPECT_NO_THROW(design.validate());

  const auto result = write();
  ASSERT_TRUE(result.success) << result.reason;
  EXPECT_FALSE(store.contains(pg_seed));
  EXPECT_FALSE(store.contains(child));
  EXPECT_EQ(store.instanceTerm(sink_two_clock).net, source_net);
  EXPECT_EQ(store.blockTerm(observer).net, source_net);
  EXPECT_TRUE(store.instanceTerms(power_net).empty());
  EXPECT_TRUE(store.instanceTerms(ground_net).empty());
  EXPECT_NO_THROW(design.validate());
}
