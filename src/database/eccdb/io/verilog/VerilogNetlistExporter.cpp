// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "verilog/VerilogNetlistExporter.h"
#include "verilog/VerilogSignalName.h"

#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "design/DesignStore.h"
#include "detail/GzipStreamBuf.h"
#include "library/LibraryStore.h"

namespace eccdb {
namespace {

bool letter(char c)
{
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

std::string identifier(std::string_view name)
{
  constexpr std::string_view keywords
      = " always and assign automatic begin buf bufif0 bufif1 case casex casez cell cmos config deassign default defparam design "
        "disable edge else end endcase endconfig endfunction endgenerate endmodule endprimitive endspecify endtable endtask event "
        "for force forever fork function generate genvar highz0 highz1 if ifnone incdir include initial inout input instance integer "
        "join large liblist library localparam macromodule medium module nand negedge nmos nor noshowcancelled not notif0 notif1 or "
        "output parameter pmos posedge primitive pull0 pull1 pulldown pullup pulsestyle_onevent pulsestyle_ondetect rcmos real "
        "realtime reg release repeat rnmos rpmos rtran rtranif0 rtranif1 scalared showcancelled signed small specify specparam "
        "strong0 strong1 supply0 supply1 table task time tran tranif0 tranif1 tri tri0 tri1 triand trior trireg unsigned use "
        "uwire vectored wait wand weak0 weak1 while wire wor xnor xor logic bit byte int string class interface package modport ";
  if (name.empty() || std::ranges::any_of(name, [](unsigned char c) { return c <= ' ' || c >= 127; })) {
    throw std::invalid_argument("name cannot be represented as a Verilog identifier: " + std::string(name));
  }
  if (letter(name.front()) && std::ranges::all_of(name, [](char c) { return letter(c) || (c >= '0' && c <= '9') || c == '$'; })
      && keywords.find(" " + std::string(name) + " ") == std::string_view::npos) {
    return std::string(name);
  }
  return "\\" + std::string(name) + " ";
}

// In a DEF COMPONENT, rf\[0\]_reg names the logical instance rf[0]_reg.
// In a Verilog escaped identifier, those interior backslashes are literal.
// Decode only quoted numeric subscripts, leaving other escape pairs intact.
std::string componentName(std::string_view name, std::string_view delimiters)
{
  if (delimiters.size() != 2) return std::string(name);
  std::string result;
  result.reserve(name.size());
  for (size_t i = 0; i < name.size();) {
    if (name[i] != '\\' || i + 1 == name.size()) {
      result += name[i++];
      continue;
    }
    if (name[i + 1] == delimiters.front()) {
      const auto begin = i + 2;
      auto end = begin;
      while (end < name.size() && name[end] >= '0' && name[end] <= '9') ++end;
      if (end > begin && end + 1 < name.size() && name[end] == '\\' && name[end + 1] == delimiters.back()) {
        result.append(name.substr(i + 1, end - i - 1));
        result += delimiters.back();
        i = end + 2;
        continue;
      }
    }
    result.append(name.substr(i, 2));
    i += 2;
  }
  return result;
}

template <class Use>
bool isPg(Use use)
{
  return use == Use::kPower || use == Use::kGround;
}

const char* direction(DesignBlockTermDirection direction)
{
  switch (direction) {
    case DesignBlockTermDirection::kInput:
      return "input";
    case DesignBlockTermDirection::kOutput:
      return "output";
    default:
      return "inout";
  }
}

struct Signal
{
  std::string_view name;
  DesignBlockTermDirection direction = DesignBlockTermDirection::kNone;
};

struct Declaration
{
  std::string_view name;
  DesignBlockTermDirection direction;
  std::map<int, std::string_view> bits;
};

// Group flattened bit names into vectors. A scalar with the same base, mixed
// directions, or holes in the index set keeps the original escaped bit names.
class Signals
{
 public:
  Signals(const std::map<std::string_view, Signal>& signals, std::string_view delimiters)
  {
    std::map<std::string_view, Declaration> buses;
    for (const auto& [name, signal] : signals) {
      const auto start = delimiters.size() == 2 ? name.rfind(delimiters.front()) : std::string_view::npos;
      if (start == std::string_view::npos || start == 0 || start + 2 >= name.size() || name.back() != delimiters.back()) {
        scalar(signal);
        continue;
      }
      const auto base = name.substr(0, start);
      const auto number = name.substr(start + 1, name.size() - start - 2);
      int index = 0;
      const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), index);
      if (error != std::errc{} || end != number.data() + number.size() || std::to_string(index) != number || signals.contains(base)) {
        scalar(signal);
        continue;
      }
      auto& bus = buses.try_emplace(base, Declaration{base, signal.direction, {}}).first->second;
      bus.bits.emplace(index, name);
    }

    for (auto& [base, bus] : buses) {
      const auto width = static_cast<int64_t>(bus.bits.rbegin()->first) - bus.bits.begin()->first + 1;
      if (std::cmp_not_equal(width, bus.bits.size())
          || std::ranges::any_of(bus.bits, [&](const auto& bit) { return signals.at(bit.second).direction != bus.direction; })) {
        for (const auto& [index, name] : bus.bits) {
          scalar(signals.at(name));
        }
        continue;
      }
      const auto emitted = identifier(base);
      for (const auto& [index, name] : bus.bits) {
        _references.emplace(name, emitted + "[" + std::to_string(index) + "]");
      }
      declarations.emplace(base, std::move(bus));
    }
  }

  [[nodiscard]] const std::string& ref(std::string_view name) const { return _references.at(name); }

  std::map<std::string_view, Declaration> declarations;

 private:
  void scalar(Signal signal)
  {
    _references.emplace(signal.name, identifier(signal.name));
    declarations.emplace(signal.name, Declaration{signal.name, signal.direction, {}});
  }

  std::map<std::string_view, std::string> _references;
};

class NetlistWriter
{
 public:
  NetlistWriter(std::ostream& output, const DesignStore& design, const LibraryStore& library, const VerilogExportOptions& options)
      : _output(output), _netlist(design.netlistStorage()), _library(library), _options(options), _info(design.globalStorage().info())
  {
  }

  void write()
  {
    std::map<std::string_view, Signal> names;
    std::map<std::string_view, const DesignBlockTerm*> ports;
    _netlist.forEachBlockTerm([&](auto, const DesignBlockTerm& pin) {
      if (_options.include_pg_nets || !isPg(pin.use)) {
        ports.emplace(pin.name, &pin);
        const auto dir = pin.direction == DesignBlockTermDirection::kNone ? DesignBlockTermDirection::kInOut : pin.direction;
        names.emplace(pin.name, Signal{pin.name, dir});
      }
    });
    for (const auto& [name, pin] : ports) {
      const auto net = connection(pin->net, pin->special_net);
      if (net && pin->direction != DesignBlockTermDirection::kInput && pin->direction != DesignBlockTermDirection::kOutput) {
        const auto& net_name = _netlist.net(net).name;
        const auto [alias, inserted] = _net_aliases.emplace(net.entity(), name);
        if ((!inserted && alias->second != name) || (net_name != name && ports.contains(net_name))) {
          throw std::invalid_argument("multiple Verilog ports share bidirectional net " + net_name);
        }
      }
    }
    for (const auto id : _netlist.nets()) {
      const auto& net = _netlist.net(id);
      if (!visible(id) || _net_aliases.contains(id.entity())) continue;
      std::string_view name = net.name;
      // A buffer can move a port to another net without renaming the old
      // internal wire. Verilog puts both names in the same module scope.
      const auto port = ports.find(name);
      if (port != ports.end() && connection(port->second->net, port->second->special_net) != id) {
        name = _net_aliases.emplace(id.entity(), verilog_detail::internalWireName(_netlist, net.name)).first->second;
      }
      names.try_emplace(name, Signal{name});
    }
    const Signals signals(names, _info.bus_bit_characters);
    auto instances = _netlist.instances();
    std::set<std::string_view> projected;
    for (const auto id : instances) {
      const auto& instance = _netlist.instance(id);
      if (!(instance.flags & DesignInstanceFlag::kDefNameEscapes)) continue;
      auto logical = componentName(instance.name, _info.bus_bit_characters);
      if (logical == instance.name) continue;
      const auto& name = _instance_aliases.emplace(id.entity(), std::move(logical)).first->second;
      if (_netlist.findInstance(name) || signals.declarations.contains(name) || !projected.insert(name).second) {
        throw std::invalid_argument("ambiguous Verilog instance name after DEF decoding: " + name);
      }
    }

    _output << "module " << identifier(_info.name) << '(';
    bool first = true;
    for (const auto& [name, decl] : signals.declarations) {
      if (decl.direction != DesignBlockTermDirection::kNone) {
        _output << (first ? "" : ", ") << identifier(name);
        first = false;
      }
    }
    _output << ");\n";

    for (const auto& [name, decl] : signals.declarations) {
      _output << "  " << (decl.direction == DesignBlockTermDirection::kNone ? "wire" : direction(decl.direction)) << ' ';
      if (!decl.bits.empty()) {
        _output << '[' << decl.bits.rbegin()->first << ':' << decl.bits.begin()->first << "] ";
      }
      _output << identifier(name) << ";\n";
    }

    for (const auto& [name, pin] : ports) {
      const auto net = connection(pin->net, pin->special_net);
      if (!net || netName(net) == name) {
        continue;
      }
      const auto& port = signals.ref(name);
      const auto& wire = signals.ref(netName(net));
      if (pin->direction == DesignBlockTermDirection::kInput) {
        _output << "  assign " << wire << " = " << port << ";\n";
      } else {
        _output << "  assign " << port << " = " << wire << ";\n";
      }
    }

    std::ranges::sort(instances, {}, [&](auto id) -> const std::string& { return _netlist.instance(id).name; });
    for (const auto id : instances) {
      writeInstance(id, signals);
    }
    _output << "endmodule\n";
  }

 private:
  bool visible(DesignNetId id) const
  {
    return id && (_options.include_pg_nets || (!_netlist.isSpecialNet(id) && !isPg(_netlist.net(id).use)));
  }

  DesignNetId connection(DesignNetId regular, DesignNetId special) const
  {
    if (visible(regular)) {
      return regular;
    }
    return visible(special) ? special : DesignNetId{};
  }

  std::string_view netName(DesignNetId id) const
  {
    const auto alias = _net_aliases.find(id.entity());
    return alias == _net_aliases.end() ? _netlist.net(id).name : alias->second;
  }

  void writeInstance(DesignInstanceId id, const Signals& signals)
  {
    const auto& instance = _netlist.instance(id);
    const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
    const bool tie_high = master.type == LibraryCellMasterType::kCoreTieHigh;
    const bool constant = !_options.include_pg_nets && (tie_high || master.type == LibraryCellMasterType::kCoreTieLow);
    if (_options.exclude_cell_names.contains(master.name)) {
      return;
    }

    std::map<std::string_view, std::string_view> connections;
    for (const auto pin_id : _netlist.instanceTerms(id)) {
      const auto& pin = _netlist.instanceTerm(pin_id);
      const auto& term = _library.masterTermStorage().masterTerm(pin.master_term);
      if ((!_options.include_pg_nets && isPg(term.use)) || (constant && term.direction != LibraryMasterTermDirection::kOutput)) {
        continue;
      }
      const auto special = _options.include_pg_nets ? _netlist.specialNetForInstanceTerm(pin_id) : DesignNetId{};
      const auto net = connection(pin.net, special);
      if (net) {
        connections.emplace(term.name, netName(net));
      }
    }

    if (constant) {
      for (const auto& [term, net] : connections) {
        _output << "  assign " << signals.ref(net) << " = " << (tie_high ? "1'b1" : "1'b0") << ";\n";
      }
      return;
    }

    const auto alias = _instance_aliases.find(id.entity());
    const auto& name = alias == _instance_aliases.end() ? instance.name : alias->second;
    _output << "  " << identifier(master.name) << ' ' << identifier(name) << " (";
    bool first = true;
    for (const auto& [term, net] : connections) {
      _output << (first ? "" : ", ") << '.' << identifier(term) << '(' << signals.ref(net) << ')';
      first = false;
    }
    _output << ");\n";
  }

  std::ostream& _output;
  const DesignNetlistStorage& _netlist;
  const LibraryStore& _library;
  const VerilogExportOptions& _options;
  const DesignInfo& _info;
  std::map<DesignEntity, std::string> _net_aliases;
  std::map<DesignEntity, std::string> _instance_aliases;
};

}  // namespace

void VerilogNetlistExporter::write(std::ostream& output, const DesignStore& design, const LibraryStore& library,
                                   const VerilogExportOptions& options)
{
  NetlistWriter{output, design, library, options}.write();
  if (!output) {
    throw std::runtime_error("failed to write structural Verilog");
  }
}

void VerilogNetlistExporter::write(const std::filesystem::path& path, const DesignStore& design, const LibraryStore& library,
                                   const VerilogExportOptions& options)
{
  if (path.extension() == ".gz") {
    const auto file = io_detail::openGzip(path, "wb");
    if (!file) {
      throw std::runtime_error("cannot open gzip Verilog output: " + path.string());
    }
    io_detail::GzipOutputBuffer buffer(file);
    std::ostream output(&buffer);
    write(output, design, library, options);
    if (!buffer.finish()) {
      throw std::runtime_error("failed to finish gzip Verilog output");
    }
    return;
  }

  std::ofstream output(path);
  if (!output) {
    throw std::runtime_error("cannot open Verilog output: " + path.string());
  }
  write(output, design, library, options);
  output.close();
  if (!output) {
    throw std::runtime_error("failed to close Verilog output: " + path.string());
  }
}

}  // namespace eccdb
