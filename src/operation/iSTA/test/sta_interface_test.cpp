// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <any>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>

#include "DataManager.hpp"
#include "IdbLayout.h"
#include "STAInterface.hpp"
#include "SdcCommand.hpp"
#include "idm.h"
#include "tcl_register_ista.h"

using namespace ista;

static void require(bool value, const char* message)
{
  if (!value)
    throw std::runtime_error(message);
}

struct DesignFixture
{
  idb::IdbLefService lef;
  idb::IdbLayout& layout = *lef.get_layout();
  idb::IdbDefService service{&layout};
  idb::IdbDefService* saved_service = dmInst->get_idb_def_service();
  idb::IdbLefService* saved_lef = dmInst->get_idb_lef_service();
  std::string saved_sdc = dmInst->get_config().get_sdc_path();
  std::filesystem::path directory = std::filesystem::temp_directory_path() / ("ista-interface-" + std::to_string(getpid()));

  std::filesystem::path sdc_file = directory.string() + ".sdc";

  DesignFixture()
  {
    auto* design = service.get_design();
    design->set_design_name("interface_contract");
    auto* net = design->get_net_list()->add_net("wire", idb::IdbConnectType::kSignal);
    for (const auto* name : {"in", "out", "other"}) {
      auto* pin = design->get_io_pin_list()->add_pin_list(name);
      pin->set_as_io();
      auto* term = pin->set_term();
      term->set_direction(std::string(name) == "in" ? idb::IdbConnectDirection::kInput : idb::IdbConnectDirection::kOutput);
      term->set_type(idb::IdbConnectType::kSignal);
      pin->set_net(net);
      net->add_io_pin(pin);
    }
    dmInst->set_idb_def_service(&service);
    dmInst->set_idb_lef_service(&lef);
    std::ofstream(sdc_file) << "set_input_transition 0.1 [get_ports in]\n";
    dmInst->get_config().get_sdc_path() = sdc_file.string();
  }
  ~DesignFixture()
  {
    dmInst->set_idb_def_service(saved_service);
    dmInst->set_idb_lef_service(saved_lef);
    dmInst->get_config().get_sdc_path() = saved_sdc;
    std::filesystem::remove_all(directory);
    std::filesystem::remove(sdc_file);
  }
};

static void checkSlackExport(STAInterface& sta)
{
  auto& groups = STADM.getDatabase().pathGroups();
  auto& group = groups.emplace_back();
  group.setName("async");
  auto& paths = group.endpointPaths()["ff:RN"];
  for (const auto check : {TimingCheckType::kRecovery, TimingCheckType::kRemoval, TimingCheckType::kClockGatingSetup, TimingCheckType::kClockGatingHold}) {
    auto& path = paths.emplace_back();
    path.set_start_point("in");
    path.set_end_point("ff:RN");
    path.set_clock_name("launch");
    path.set_capture_clock_name("capture");
    path.set_check_type(check);
    path.set_analysis_type(check == TimingCheckType::kRecovery || check == TimingCheckType::kClockGatingSetup ? AnalysisType::kMax : AnalysisType::kMin);
    path.set_path_delay(2.5);
    path.set_required_time(3.);
  }
  paths.front().set_clock_name("");
  auto storage = std::make_shared<TimingPathStorage>(std::make_shared<StringTable>());
  TimingPathNode node;
  node.arrival = 2.5;
  node.arc_delay = 0.75;
  paths.front().setTrace(storage, storage->append(node));
  const auto rows = sta.exportSlackData();
  require(rows.size() >= paths.size(), "missing retained paths");
  const auto offset = rows.size() - paths.size();
  require(rows[offset].launch_clock.empty(), "missing launch clock was invented during export");
  require(rows[offset].check == "recovery" && rows[offset + 1].check == "removal" && rows[offset + 2].check == "clock_gating_setup"
              && rows[offset + 3].check == "clock_gating_hold",
          "slack export confused analysis mode with check type");
  require(rows.back().analysis_type == "hold" && rows.back().path_group == "async" && rows.back().startpoint == "in" && rows.back().launch_clock == "launch"
              && rows.back().capture_clock == "capture",
          "path identity lost");
  require(rows.back().arrival == 2.5 && rows.back().points.empty(), "summary arrival depended on an expanded trace");
  require(paths.front().hasDeferredPoints() && rows[offset].points.at(0).arc_delay == 0.75, "slack export retained expanded points");
  groups.pop_back();
}

int main()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  DesignFixture fixture;
  auto& sta = STAInterface::getInst();
  sta.initSTA({{"-temp_directory_path", fixture.directory.string()},
               {"-thread_number", int32_t{1}},
               {"-output_timing_reports", int32_t{0}},
               {"-output_timing_features", int32_t{0}}});
  require(STADM.getDatabase().sdc().get_sdc_file_path() == fixture.sdc_file.string()
              && STADM.getDatabase().sdc().get_port_constraint_map().at("in").get_input_transition(AnalysisType::kMax, TransType::kRise) == 0.1,
          "session did not read the configured SDC path");
  require(SdcCommand::getInst().evalString("create_clock -name clock -period 10; set_input_delay -clock clock 1 [get_ports in]; "
                                           "set_output_delay -clock clock 2 [get_ports {out other}]; "
                                           "set_load -min 0.1 [get_ports out]; set_load -min 0.2 [get_ports other]")
              == TCL_OK,
          "constraint setup failed");
  require(!sta.isModelReady() && !sta.isTimingReady(), "initialized session published a stale timing state");
  sta.prepareTimingModel();
  require(sta.isModelReady() && !sta.isTimingReady(), "structural model preparation published the wrong ready state");
  const auto structural_model = sta.exportTimingModel();
  require(structural_model.phase_calls
              == std::map<std::string, int64_t>{{"structural_preparation", 1},
                                                {"clock_network", 1},
                                                {"clock_propagation", 0},
                                                {"data_slew", 0},
                                                {"data_arrival", 0},
                                                {"required", 0},
                                                {"path_analysis", 0},
                                                {"delay_graph_initialization", 0}},
          "model preparation executed a full numeric timing phase");
  require(structural_model.sparse.enabled && !structural_model.pins.empty(), "model-only export did not publish the structural sparse model");
  require(structural_model.min_launches.size() == 2 && structural_model.min_contexts.size() == 4, "model-only export lost the min launch/endpoint rules");
  const auto structural_max_only = sta.exportTimingModel(/*include_min=*/false);
  require(structural_max_only.sparse.enabled && !structural_max_only.sparse_min.enabled,
          "max-only model export must enable sparse max and skip sparse_min");
  require(structural_max_only.min_launches.empty() && structural_max_only.min_contexts.empty(),
          "max-only model export must skip min launch/context export");
  require(structural_max_only.sparse.states.size() == structural_model.sparse.states.size()
              && structural_max_only.sparse.checks.size() == structural_model.sparse.checks.size(),
          "max-only model export must preserve identical max sparse model");
  for (const auto& seed : structural_model.min_launches)
    require(seed.start_point == "in" && seed.arrival_ps == structural_model.time_unit_ps, "model-only min seed lost the SDC input delay");
  for (const auto& pin : structural_model.pins) {
    const double expected = pin.name == "out" ? 0.1 : pin.name == "other" ? 0.2 : 0.0;
    require(std::abs(pin.min_output_rise_load_pf - expected * structural_model.capacitance_unit_pf) < 1E-12
                && std::abs(pin.min_output_fall_load_pf - expected * structural_model.capacitance_unit_pf) < 1E-12,
            "min endpoint external load includes another pin's load on the same net");
  }
  require(!sta.isTimingReady(), "model-only export published numeric timing as ready");
  sta.runSTA();
  require(sta.isTimingReady(), "successful analysis is not ready");
  require(!STADM.getConfig().output_sdf, "output_sdf should default to false");
  const auto sdf_path = fixture.directory / "sdf_writer/interface_contract.sdf";
  auto check_sdf = [&] {
    std::ifstream file(sdf_path);
    const std::string sdf(std::istreambuf_iterator<char>(file), {});
    require(sdf.starts_with("(DELAYFILE") && sdf.find("(SDFVERSION \"3.0\")") != std::string::npos
                && sdf.find("(DESIGN \"interface_contract\")") != std::string::npos && sdf.ends_with(")\n"),
            "missing or invalid SDF");
  };
  require(!std::filesystem::exists(sdf_path), "default runSTA wrote SDF without -output_sdf 1");
  checkSlackExport(sta);
  const auto complete = sta.exportTimingData();
  require(complete.phase_calls
              == std::map<std::string, int64_t>{{"structural_preparation", 1},
                                                {"clock_network", 2},
                                                {"clock_propagation", 1},
                                                {"data_slew", 1},
                                                {"data_arrival", 1},
                                                {"required", 1},
                                                {"path_analysis", 1},
                                                {"delay_graph_initialization", 1}},
          "complete STA did not record its actual numeric phases");
  require(!complete.pins.empty(), "successful export is empty");
  require(complete.min_launches.size() == structural_model.min_launches.size() && complete.min_contexts.size() == structural_model.min_contexts.size(),
          "model-only and complete preparation produced different min domains");
  for (std::size_t index = 0; index < complete.min_contexts.size(); ++index) {
    const auto& expected = complete.min_contexts[index];
    const auto& actual = structural_model.min_contexts[index];
    require(actual.end_point == expected.end_point && actual.path_tag == expected.path_tag
                && actual.required_ps - actual.check_time_ps == expected.required_ps - expected.check_time_ps,
            "model-only and complete preparation produced different min required rules");
  }

  require(SdcCommand::getInst().evalString("get_ports out") == TCL_OK && sta.isTimingReady(), "read-only SDC query invalidated timing");
  require(SdcCommand::getInst().evalString("set_load 0.25 [get_ports out]") == TCL_OK, "load edit failed");
  require(!sta.isTimingReady(), "SDC edit left stale timing export ready");
  bool stale_rejected = false;
  try {
    sta.exportTimingData();
  } catch (const std::runtime_error&) {
    stale_rejected = true;
  }
  require(stale_rejected, "SDC edit allowed export of old timing");
  sta.runSTA();
  require(sta.isTimingReady(), "SDC edit did not recover after reanalysis");
  require(SdcCommand::getInst().evalString("set_load 0.4 [get_ports out]; unknown_sdc_command") == TCL_ERROR, "intended partial SDC failure did not occur");
  require(!sta.isTimingReady(), "partially failed SDC script retained old timing validity");
  sta.runSTA();
  require(sta.isTimingReady(), "partial script changes could not be reanalyzed");

  tcl::registerCmdSTA();
  auto* engine = ecc::ScriptEngine::getOrCreateInstance();
  for (double value : {-1., std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    std::string diagnostic;
    require(!sta.tryInitConstraints({{"-small_net_limit_ps", value}}, diagnostic) && !diagnostic.empty(),
            "constraint-only initialization accepted an invalid small network limit");
    require(sta.isTimingReady(), "constraint-only validation destroyed the live timing session");
  }
  for (const auto* value : {"-1", "Inf", "NaN"}) {
    const std::string command = std::string("init_sta -small_net_limit_ps ") + value;
    require(engine->evalString(command.c_str()) == TCL_ERROR, "invalid small network limit was accepted by Tcl");
    require(sta.isTimingReady(), "invalid small network limit destroyed the live timing session");
  }
  for (const auto* option : {"-check_constant_capacitance", "-output_sdf", "-input_pins"}) {
    const std::string command = std::string("init_sta ") + option + " 2";
    require(engine->evalString(command.c_str()) == TCL_ERROR, "invalid calculation/check switch was accepted by Tcl");
    require(sta.isTimingReady(), "invalid switch mutated the live timing session");
  }
  const auto path = fixture.directory / "effective.sdc";
  Tcl_SetVar(engine->get_interp(), "destination", path.c_str(), TCL_GLOBAL_ONLY);
  require(engine->evalString("write_sdc -nosplit $destination") == TCL_OK, "public write_sdc failed on initialized session");
  require(std::filesystem::file_size(path) > 0, "public write_sdc produced no data");
  require(engine->evalString("write_sdc") == TCL_ERROR, "public write_sdc retained previous filename");
  require(engine->evalString("write_sdc -version 1.9 $destination") == TCL_ERROR, "public write_sdc accepted unsupported version");
  require(engine->evalString("info commands output_sdc") == TCL_OK && std::string(engine->getResult()).empty(), "obsolete output_sdc still registered");

  for (const auto operation : {&STAInterface::runSTA, &STAInterface::extractLib}) {
    auto& pin = STADM.getDatabase().network().pins().at("out");
    pin.set_direction(PinDirection::kInput);  // Both ports now drive the same net.
    bool failed = false;
    try {
      (sta.*operation)();
    } catch (const std::runtime_error& error) {
      failed = std::string(error.what()).find("multiple driver") != std::string::npos;
    }
    require(failed, "reanalysis did not encounter the intended graph failure");
    require(!sta.isTimingReady(), "failed reanalysis retained stale ready status");
    bool rejected = false;
    try {
      sta.exportTimingData();
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    require(rejected, "partial analysis was exported as ready timing");
    pin.set_direction(PinDirection::kOutput);
    sta.runSTA();
    require(sta.isTimingReady() && !sta.exportTimingData().pins.empty(), "repaired analysis did not recover");
  }
  // A partially read SDC must invalidate both the old model and its timing.
  std::ofstream(fixture.sdc_file) << "set_input_transition 0.2 [get_ports in]\nunknown_sdc_command\n";
  const bool init_ok = sta.initSTA({{"-temp_directory_path", fixture.directory.string()}, {"-thread_number", int32_t{1}}});
  require(!init_ok, "invalid SDC did not fail initialization");
  require(!sta.isInitialized() && !sta.isTimingReady(), "failed initialization retained an initialized or ready session");
  for (int operation : {0, 1, 2}) {
    bool rejected = false;
    try {
      if (operation == 0)
        sta.exportTimingData();
      if (operation == 1)
        sta.runSTA();
      if (operation == 2)
        sta.writeSdc((fixture.directory / "invalid.sdc").string());
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    require(rejected, "failed initialization published a partial model");
  }
  std::ofstream(fixture.sdc_file) << "set_input_transition 0.1 [get_ports in]\n";
  sta.initSTA({{"-temp_directory_path", fixture.directory.string()},
               {"-thread_number", int32_t{1}},
               {"-output_timing_reports", int32_t{0}},
               {"-output_timing_features", int32_t{0}}});
  sta.runSTA();
  require(sta.isTimingReady() && !sta.exportTimingData().pins.empty(), "valid reinitialization did not recover");
  sta.extractLib();
  require(sta.isTimingReady(), "successful model extraction lost completed timing");
  sta.destroySTA();
  require(!sta.isTimingReady(), "destroy retained ready timing");
  Tcl_SetVar(engine->get_interp(), "sta_dir", fixture.directory.c_str(), TCL_GLOBAL_ONLY);
  for (const auto& [option, expected] : {std::pair{"-input_pins 0", false}, std::pair{"", true}, std::pair{"-input_pins 1", true}}) {
    const std::string command = std::string("init_sta -temp_directory_path $sta_dir -thread_number 1 ") + option;
    require(engine->evalString(command.c_str()) == TCL_OK, "Tcl report initialization failed");
    require(STADM.getConfig().input_pins == expected, "Tcl input pin setting was lost");
    sta.destroySTA();
  }
  for (const auto& [option, expected] : {std::pair{"", false}, std::pair{"-output_sdf 0", false}, std::pair{"-output_sdf 1", true}}) {
    const std::string command = std::string("init_sta -temp_directory_path $sta_dir -thread_number 1 ") + option;
    require(engine->evalString(command.c_str()) == TCL_OK, "Tcl SDF initialization failed");
    require(STADM.getConfig().output_sdf == expected, "Tcl output_sdf default or override was lost");
    sta.destroySTA();
  }
  for (int32_t output_sdf : {0, 1}) {
    require(sta.initSTA({{"-temp_directory_path", fixture.directory.string()}, {"-thread_number", int32_t{1}}, {"-output_sdf", output_sdf}}),
            "STA output fixture failed");
    sta.runSTA();
    require(sta.isTimingReady(), "missing timing metrics");
    const auto timing = sta.exportTimingData();
    bool checked_input = false;
    for (const auto& pin : timing.pins) {
      if (pin.name != "in")
        continue;
      const double expected = 0.1 * timing.time_unit_ps;
      for (double slew : {pin.min_rise_slew_ps, pin.min_fall_slew_ps, pin.max_rise_slew_ps, pin.max_fall_slew_ps})
        require(std::abs(slew - expected) < 1e-9, "exported pin slew changed with the SDF output setting");
      checked_input = true;
    }
    require(checked_input, "missing input pin in timing export");
    require(std::filesystem::file_size(fixture.directory / "timing_reporter/qor_summary.rpt") > 0
                && std::filesystem::file_size(fixture.directory / "timing_reporter/qor_summary.json") > 0,
            "missing timing reports");
    if (output_sdf) {
      check_sdf();
    } else {
      require(!std::filesystem::exists(sdf_path), "disabled SDF was written");
    }
    sta.destroySTA();
  }
  const auto hierarchy = fixture.directory / "hierarchy.v";
  std::ofstream(hierarchy) << "module block(input a); endmodule\n"
                              "module interface_contract(input in, output out, output other);\n"
                              "block b(.a(in)); assign out=in; assign other=in; endmodule\n";
  const auto spef = fixture.directory / "hierarchy.spef";
  std::ofstream(spef) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "interface_contract"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET wire 0.03
*CONN
*P in I
*P out O
*P other O
*I b:a I
*CAP
1 in 0.01
2 out 0.01
3 other 0.01
*RES
1 in b:a 1
2 b:a out 10
3 b:a other 20
*END
)";
  require(dmInst->readSpef(spef.string()), "hierarchy SPEF failed to parse");
  require(sta.initSTA({{"-temp_directory_path", fixture.directory.string()}, {"-thread_number", int32_t{1}}, {"-hierarchy_verilog", hierarchy.string()}}),
          "hierarchy STA initialization failed");
  require(STADM.getDatabase().network().hierarchyPins().contains("b:a"), "hierarchy fixture did not create a boundary pin");
  require(STADM.getDatabase().parasitics().nets().contains("wire"), "parasitics were validated before hierarchy boundaries existed");
  sta.destroySTA();
  STAInterface::destroyInst();
  ecc::ScriptEngine::destroyInstance();
}
