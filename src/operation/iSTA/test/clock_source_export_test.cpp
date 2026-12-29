// SPDX-License-Identifier: MulanPSL-2.0
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "SdcTestDesign.hpp"
#include "TimingDataExporter.hpp"

int main(int, char** argv)
{
  Tcl_FindExecutable(argv[0]);
  Logger::initInst();
  DataManager::initInst();
  const auto file = std::filesystem::temp_directory_path() / ("ista-clock-sources-" + std::to_string(getpid()) + ".sdc");
  struct RemoveFile
  {
    std::filesystem::path path;
    ~RemoveFile() { std::filesystem::remove(path); }
  } remove{file};
  buildDesign();
  addPin("", "bus[0]", PinDirection::kInput);
  addNet("bus_net", {"bus[0]", "cdc/buf:UNUSED"});
  std::ofstream(file) << R"(
set clock_ports [get_ports {clk reset}]
foreach port $clock_ports {
  create_clock -name root_$port -period 10 $port
}
create_clock -name duplicate -add -period 10 [get_ports cl*]
set target [get_pins cdc/buf/Y]
create_generated_clock -name divided -master_clock root_clk \
  -source [get_ports clk] -divide_by 2 $target
create_clock -name bus_clock -period 8 [get_ports {bus[0]}]
create_clock -name net_clock -period 12 [get_nets after_net]
create_clock -name virtual_clock -period 20
)";
  SdcCommand interpreter;
  sdc::registerSdcCommands(interpreter);
  require(interpreter.evalString("source {" + file.string() + "}") == TCL_OK,
          std::string("SDC source failed: ") + Tcl_GetStringResult(interpreter.getInterp()));
  auto snapshot = TimingDataExporter::exportData(STADM.getDatabase(), STADM.getConfig());
  require(snapshot.clock_source_net_names == std::vector<std::string>{"after_net", "buf_net", "bus_net", "clock_net", "reset_net"},
          "clock source export lost Tcl-resolved port/pin/net targets or fabricated a virtual clock net");
  require(snapshot.clock_pins == std::vector<std::string>{"after_reg:CK", "cdc/sink_reg:CK", "cdc/source_reg:CK", "outside_reg:CK"},
          "clock source export changed the clock-local timing lane");
  DataManager::destroyInst();
  Logger::destroyInst();
  require(snapshot.clock_source_net_names.size() == 5, "clock source snapshot borrowed STA storage");
}
