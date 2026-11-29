// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "verilog/VerilogNetlistExporter.h"

#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <streambuf>
#include <string_view>
#include <utility>

#include "design/DesignStore.h"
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

template <class Use>
bool isPg(Use use)
{
  return use == Use::kPower || use == Use::kGround;
}

const char* direction(DesignIoPinDirection direction)
{
  switch (direction) {
    case DesignIoPinDirection::kInput:
      return "input";
    case DesignIoPinDirection::kOutput:
      return "output";
    default:
      return "inout";
  }
}

struct Signal
{
  std::string_view name;
  DesignIoPinDirection direction = DesignIoPinDirection::kNone;
};

struct Declaration
{
  std::string_view name;
  DesignIoPinDirection direction;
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
    std::map<std::string_view, const DesignIoPin*> ports;
    _netlist.forEachIoPin([&](auto, const DesignIoPin& pin) {
      if (_options.include_pg_nets || !isPg(pin.use)) {
        ports.emplace(pin.name, &pin);
        const auto dir = pin.direction == DesignIoPinDirection::kNone ? DesignIoPinDirection::kInOut : pin.direction;
        names.emplace(pin.name, Signal{pin.name, dir});
      }
    });
    for (const auto& [name, pin] : ports) {
      const auto net = connection(pin->net, pin->special_net);
      if (net && pin->direction != DesignIoPinDirection::kInput && pin->direction != DesignIoPinDirection::kOutput) {
        const auto& net_name = _netlist.net(net).name;
        const auto [alias, inserted] = _inout_names.emplace(net_name, name);
        if ((!inserted && alias->second != name) || (net_name != name && ports.contains(net_name))) {
          throw std::invalid_argument("multiple Verilog ports share bidirectional net " + net_name);
        }
      }
    }
    for (const auto id : _netlist.nets()) {
      const auto& net = _netlist.net(id);
      if (visible(id) && !_inout_names.contains(net.name)) {
        names.try_emplace(net.name, Signal{net.name});
      }
    }
    const Signals signals(names, _info.bus_bit_characters);

    _output << "module " << identifier(_info.name) << '(';
    bool first = true;
    for (const auto& [name, decl] : signals.declarations) {
      if (decl.direction != DesignIoPinDirection::kNone) {
        _output << (first ? "" : ", ") << identifier(name);
        first = false;
      }
    }
    _output << ");\n";

    for (const auto& [name, decl] : signals.declarations) {
      _output << "  " << (decl.direction == DesignIoPinDirection::kNone ? "wire" : direction(decl.direction)) << ' ';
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
      if (pin->direction == DesignIoPinDirection::kInput) {
        _output << "  assign " << wire << " = " << port << ";\n";
      } else {
        _output << "  assign " << port << " = " << wire << ";\n";
      }
    }

    auto instances = _netlist.instances();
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
    const auto& name = _netlist.net(id).name;
    const auto alias = _inout_names.find(name);
    return alias == _inout_names.end() ? std::string_view{name} : alias->second;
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
    for (const auto pin_id : _netlist.instancePins(id)) {
      const auto& pin = _netlist.instancePin(pin_id);
      const auto& term = _library.masterTermStorage().masterTerm(pin.master_term);
      if ((!_options.include_pg_nets && isPg(term.use)) || (constant && term.direction != LibraryMasterTermDirection::kOutput)) {
        continue;
      }
      const auto special = _options.include_pg_nets ? _netlist.specialNetForInstancePin(pin_id) : DesignNetId{};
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

    _output << "  " << identifier(master.name) << ' ' << identifier(instance.name) << " (";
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
  std::map<std::string_view, std::string_view> _inout_names;
};

class GzipBuffer : public std::streambuf
{
 public:
  explicit GzipBuffer(const std::filesystem::path& path) : _file(gzopen(path.c_str(), "wb"))
  {
    if (!_file) {
      throw std::runtime_error("cannot open gzip Verilog output: " + path.string());
    }
    setp(_buffer, _buffer + sizeof(_buffer));
  }

  ~GzipBuffer() override
  {
    if (_file) {
      gzclose(_file);
    }
  }

  void close()
  {
    const auto flush = sync();
    const auto result = gzclose(std::exchange(_file, nullptr));
    if (flush != 0 || result != Z_OK) {
      throw std::runtime_error("failed to finish gzip Verilog output");
    }
  }

 private:
  int sync() override
  {
    const auto size = static_cast<unsigned>(pptr() - pbase());
    if (size != 0 && gzwrite(_file, _buffer, size) != static_cast<int>(size)) {
      return -1;
    }
    setp(_buffer, _buffer + sizeof(_buffer));
    return 0;
  }

  int_type overflow(int_type ch) override
  {
    if (sync() != 0) {
      return traits_type::eof();
    }
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
      *pptr() = traits_type::to_char_type(ch);
      pbump(1);
    }
    return traits_type::not_eof(ch);
  }

  gzFile _file;
  char _buffer[32768];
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
    GzipBuffer buffer(path);
    std::ostream output(&buffer);
    write(output, design, library, options);
    buffer.close();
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
