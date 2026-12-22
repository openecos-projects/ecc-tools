// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "STAInterfaceEccdb.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "ReadLiberty.hpp"
#include "ReadParasitics.hpp"
#include "StaHierarchyEccdb.h"
#include "adapters/common/LogicConstants.h"
#include "adapters/common/TimingPinLocation.h"
#include "network/Instance.hpp"
#include "network/LinkNetwork.hpp"
#include "network/Net.hpp"
#include "network/Pin.hpp"
#include "network/PinDirection.hpp"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "spef/SpefParser.hh"
#include "storage/design/DesignStore.h"
#include "storage/library/LibraryStore.h"

namespace ista {
namespace {

[[nodiscard]] bool isSignal(const eccdb::DesignSignalUse use)
{
  return use != eccdb::DesignSignalUse::kAnalog && use != eccdb::DesignSignalUse::kPower && use != eccdb::DesignSignalUse::kGround;
}

[[nodiscard]] bool isSignal(const eccdb::LibraryMasterTermUse use)
{
  return use != eccdb::LibraryMasterTermUse::kAnalog && use != eccdb::LibraryMasterTermUse::kPower
         && use != eccdb::LibraryMasterTermUse::kGround;
}

// Verilog supplies can lack a USE annotation. Match the LEF pins, never the
// net name. Mixed signal/PG connections must remain visible to timing.
[[nodiscard]] bool isImplicitSupply(const eccdb::PhysicalDesignService& physical, eccdb::DesignNetId id)
{
  using Use = eccdb::DesignSignalUse;
  using TermUse = eccdb::LibraryMasterTermUse;
  const auto& netlist = physical.design().netlistStorage();
  const auto use = netlist.net(id).use;
  if (use != Use::kNone && use != Use::kSignal) return false;
  auto supply = Use::kNone;
  for (const auto pin : netlist.instanceTerms(id)) {
    const auto term = netlist.instanceTerm(pin).master_term;
    const auto type = physical.library().masterTermStorage().masterTerm(term).use;
    if (type != TermUse::kPower && type != TermUse::kGround) return false;
    const auto current = type == TermUse::kPower ? Use::kPower : Use::kGround;
    if (supply != Use::kNone && supply != current) return false;
    supply = current;
  }
  if (supply == Use::kNone) return false;
  for (const auto pin : netlist.blockTerms(id)) {
    const auto type = netlist.blockTerm(pin).use;
    if ((type == Use::kPower || type == Use::kGround) && type != supply) return false;
  }
  return true;
}

[[nodiscard]] PinDirection toDirection(const eccdb::LibraryMasterTermDirection direction)
{
  switch (direction) {
    case eccdb::LibraryMasterTermDirection::kInput:
      return PinDirection::kInput;
    case eccdb::LibraryMasterTermDirection::kOutput:
    case eccdb::LibraryMasterTermDirection::kOutputTriState:
      return PinDirection::kOutput;
    case eccdb::LibraryMasterTermDirection::kInOut:
    case eccdb::LibraryMasterTermDirection::kFeedThru:
      return PinDirection::kInout;
    default:
      return PinDirection::kNone;
  }
}

[[nodiscard]] PinDirection toDirection(const eccdb::DesignBlockTermDirection direction)
{
  switch (direction) {
    case eccdb::DesignBlockTermDirection::kInput:
      return PinDirection::kInput;
    case eccdb::DesignBlockTermDirection::kOutput:
      return PinDirection::kOutput;
    case eccdb::DesignBlockTermDirection::kInOut:
    case eccdb::DesignBlockTermDirection::kFeedThru:
      return PinDirection::kInout;
    default:
      return PinDirection::kNone;
  }
}

[[nodiscard]] bool isIoCell(const eccdb::LibraryCellMasterType type)
{
  return type >= eccdb::LibraryCellMasterType::kPad && type <= eccdb::LibraryCellMasterType::kPadAreaIo;
}

enum class SpefSpellingMatch : uint8_t
{
  kExact,
  kDecoded,
  kUnmatched
};

// The parser has already expanded NAME_MAP entries when this index is built.
// Keep the lookup domain-specific: a net spelling is evidence only for a net,
// and a connection/port spelling is evidence only for a timing pin. This
// avoids globally applying DEF escape syntax to semantic names supplied by an
// unrelated input source.
class SpefTimingNameIndex
{
 public:
  explicit SpefTimingNameIndex(const spef::SpefReader* reader)
  {
    if (reader == nullptr || reader->getSpefFile() == nullptr) {
      return;
    }

    const auto& exchange = *reader->getSpefFile();
    for (const auto& port : exchange.ports) {
      _pin_names.insert(spef::removeEscapes(port.name));
    }
    for (const auto& net : exchange.nets) {
      // Retain the first spelling. Two distinct declarations with the same
      // decoded key (including escapes in a shared prefix) forbid collapsing
      // that key. Repeated sections of one net remain a single spelling.
      auto [entry, inserted] = _net_names.try_emplace(spef::removeEscapes(net.name), net.name);
      if (!inserted && entry->second != net.name) entry->second = std::nullopt;
      for (const auto& connection : net.conns) {
        _pin_names.insert(spef::removeEscapes(connection.pin_port_name));
      }
    }
  }

  [[nodiscard]] std::string netName(const std::string& raw_name) const
  {
    if (_net_names.empty() || _net_names.contains(raw_name)) return raw_name;
    const auto match = _net_names.find(spef::removeEscapes(raw_name));
    return match != _net_names.end() && match->second ? match->first : raw_name;
  }

  [[nodiscard]] std::string ioPinName(const std::string& raw_name) const
  {
    if (_pin_names.empty() || _pin_names.contains(raw_name)) return raw_name;
    const auto match = _pin_names.find(spef::removeEscapes(raw_name));
    return match != _pin_names.end() ? *match : raw_name;
  }

  [[nodiscard]] SpefSpellingMatch instanceTerm(const std::string& raw_instance, const std::string& raw_term) const
  {
    if (_pin_names.empty()) {
      return SpefSpellingMatch::kUnmatched;
    }

    if (_pin_names.contains(qualifiedName(raw_instance, raw_term, ':'))
        || _pin_names.contains(qualifiedName(raw_instance, raw_term, '/'))) {
      return SpefSpellingMatch::kExact;
    }

    const auto decoded_instance = spef::removeEscapes(raw_instance);
    const auto decoded_term = spef::removeEscapes(raw_term);
    if (_pin_names.contains(qualifiedName(decoded_instance, decoded_term, ':'))
        || _pin_names.contains(qualifiedName(decoded_instance, decoded_term, '/'))) {
      return SpefSpellingMatch::kDecoded;
    }
    return SpefSpellingMatch::kUnmatched;
  }

 private:
  [[nodiscard]] static std::string qualifiedName(const std::string_view instance, const std::string_view term, const char separator)
  {
    std::string result;
    result.reserve(instance.size() + 1u + term.size());
    result.append(instance);
    result.push_back(separator);
    result.append(term);
    return result;
  }

  // Views borrow the expanded exchange for this projection only.
  std::unordered_map<std::string, std::optional<std::string_view>> _net_names;
  std::unordered_set<std::string> _pin_names;
};

void registerStaIdentifier(std::unordered_map<std::string, std::string>& raw_names,
                           const std::string_view raw_name,
                           const std::string_view timing_name,
                           const std::string_view object_kind)
{
  const auto [found, inserted] = raw_names.try_emplace(std::string{timing_name}, raw_name);
  if (!inserted) {
    throw std::runtime_error("Native iSTA cannot project " + std::string{object_kind} + " '" + found->second + "' and '"
                             + std::string{raw_name} + "': both project to '" + std::string{timing_name} + "'");
  }
}

struct BoundsAccumulator
{
  bool has_value = false;
  eccdb::Rect value;

  void add(const eccdb::Rect rectangle)
  {
    value = has_value ? value.united(rectangle) : rectangle;
    has_value = true;
  }

  void add(std::span<const eccdb::Point> points)
  {
    if (points.empty()) return;
    add(eccdb::pointBounds(points));
  }
};

void setInstancePinLocation(Pin& pin, const eccdb::PhysicalDesignService& physical, eccdb::DesignInstanceId instance,
                            eccdb::LibraryMasterTermId term, eccdb::Point location, eccdb::adapters::MasterPinAnchors* cache = nullptr)
{
  if (physical.isPlaced(instance)) {
    const auto anchor = cache ? cache->get(term) : eccdb::adapters::timingMasterPinLocation(physical, term);
    if (anchor) {
      location = physical.placeInstanceMasterPoint(instance, *anchor);
    }
  }
  pin.set_x(location.x);
  pin.set_y(location.y);
}

void setLocation(Pin& pin, const BoundsAccumulator& bounds, const eccdb::Point fallback)
{
  if (bounds.has_value) {
    pin.set_x((static_cast<double>(bounds.value.ll_x) + static_cast<double>(bounds.value.ur_x)) / 2.0);
    pin.set_y((static_cast<double>(bounds.value.ll_y) + static_cast<double>(bounds.value.ur_y)) / 2.0);
  } else {
    pin.set_x(fallback.x);
    pin.set_y(fallback.y);
  }
}

}  // namespace

namespace detail {

// A port-only view must use the same reference library and reject the same
// missing signal models as a full import. Fall back to the full projection
// for inputs whose pin spellings or library binding need its diagnostics.
bool preparePortView(const eccdb::PhysicalDesignService& physical, const NativeTimingInputs& inputs)
{
  if (!inputs.defer_internal_network || inputs.liberty_libraries.empty())
    return false;
  std::set<std::string> signal_masters;
  const auto& nets = physical.design().netlistStorage();
  bool supported = true;
  nets.forEachBlockTerm([&](auto, const auto& pin) {
    if (pin.name.find(':') != std::string::npos)
      supported = false;
  });
  ReadLiberty::MasterCounts counts;
  nets.forEachInstance([&](auto, const auto& instance, auto pins) {
    if (!supported)
      return;
    if (instance.name.find(':') != std::string::npos) {
      supported = false;
      return;
    }
    const auto& name = physical.master(instance.master).name;
    ++counts[name];
    for (auto id : pins) {
      const auto& term = physical.masterTerm(nets.instanceTerm(id).master_term);
      if (!isSignal(term.use))
        continue;
      signal_masters.insert(name);
      if (toDirection(term.direction) == PinDirection::kNone) {
        supported = false;
        return;
      }
    }
  });
  if (!supported || counts.empty())
    return false;
  auto& database = STADM.getDatabase();
  return ReadLiberty(database.liberty(), database.network()).readMetadata(inputs.liberty_libraries, counts, signal_masters);
}

void populateDatabaseFromEccdb(eccdb::DatabaseContext& context, const NativeTimingInputs& timing_inputs)
{
  if (context.technology() == nullptr || context.library() == nullptr) {
    throw std::runtime_error("Native iSTA requires EccDB Design, Tech, and Library stores");
  }

  const eccdb::PhysicalDesignService physical{context};
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  const eccdb::adapters::LogicConstants constants{physical};
  const auto& library = *context.library();
  auto& database = STADM.getDatabase();
  auto& network = database.network();
  network = {};
  database.graph() = Graph{network.stringStorage()};
  database.liberty() = {};
  database.parasitics() = {};

  const SpefTimingNameIndex spef_names{timing_inputs.spef_reader};
  std::unordered_map<std::string, std::string> instance_names;
  std::unordered_map<std::string, std::string> pin_names;
  std::unordered_map<std::string, std::string> net_names;
  std::unordered_map<uint64_t, std::string> instance_pin_names;
  std::unordered_map<uint64_t, std::string> io_pin_names;
  eccdb::adapters::MasterPinAnchors master_anchors{physical};

  if (physical.hasDesignInfo()) {
    network.setName(design.globalStorage().info().name);
  }

  const bool ports_only = preparePortView(physical, timing_inputs);
  if (!ports_only)
    netlist.forEachInstance([&](const auto instance_id, const auto& instance, const auto instance_pins) {
      const auto& master = library.cellMasterStorage().cellMaster(instance.master);
      bool has_exact_spef_pin = false;
      bool has_decoded_spef_pin = false;
      for (const auto pin_id : instance_pins) {
        const auto& instance_pin = netlist.instanceTerm(pin_id);
        const auto& term = library.masterTermStorage().masterTerm(instance_pin.master_term);
        if (!isSignal(term.use)) {
          continue;
        }
        const auto match = spef_names.instanceTerm(instance.name, term.name);
        has_exact_spef_pin |= match == SpefSpellingMatch::kExact;
        has_decoded_spef_pin |= match == SpefSpellingMatch::kDecoded;
      }
      const auto decoded_instance_name = spef::removeEscapes(instance.name);
      if (has_exact_spef_pin && has_decoded_spef_pin && decoded_instance_name != instance.name) {
        throw std::runtime_error("Native iSTA cannot project instance '" + instance.name
                                 + "': its SPEF connections use both raw and decoded spellings");
      }

      const auto instance_name = has_decoded_spef_pin ? decoded_instance_name : instance.name;
      registerStaIdentifier(instance_names, instance.name, instance_name, "instance");
      Instance target;
      target.set_instance_id(static_cast<uint64_t>(instance_id.packed()));
      target.set_instance_name(instance_name);
      target.set_cell_name(master.name);
      target.set_is_io_cell(isIoCell(master.type));
      network.instances().try_emplace(instance_name, std::move(target));

      for (const auto pin_id : instance_pins) {
        const auto& instance_pin = netlist.instanceTerm(pin_id);
        const auto& term = library.masterTermStorage().masterTerm(instance_pin.master_term);
        if (!isSignal(term.use)) {
          continue;
        }
        const auto match = spef_names.instanceTerm(instance.name, term.name);
        const auto pin_name = match == SpefSpellingMatch::kDecoded ? spef::removeEscapes(term.name) : term.name;
        const auto full_name = instance_name + ":" + pin_name;
        const auto raw_full_name = instance.name + ":" + term.name;
        registerStaIdentifier(pin_names, raw_full_name, full_name, "pin");
        Pin target_pin;
        target_pin.set_pin_name(network.strings(), pin_name);
        target_pin.set_full_name(network.strings(), full_name);
        target_pin.set_instance_name(network.strings(), instance_name);
        target_pin.set_direction(toDirection(term.direction));
        if (const auto value = constants.instancePinValue(pin_id)) {
          target_pin.set_constant_value(*value ? TimingCaseValue::kOne : TimingCaseValue::kZero);
        }
        setInstancePinLocation(target_pin, physical, instance_id, instance_pin.master_term, instance.origin, &master_anchors);
        network.pins().try_emplace(full_name, std::move(target_pin));
        instance_pin_names.emplace(static_cast<uint64_t>(pin_id.packed()), full_name);
      }
    });

  std::unordered_set<uint64_t> implicit_supplies;
  physical.forEachRegularNet([&](const auto id, const auto&) {
    if (isImplicitSupply(physical, id)) implicit_supplies.insert(id.packed());
  });
  netlist.forEachBlockTerm([&](const auto pin_id, const auto& pin) {
    if (!isSignal(pin.use) || (pin.net && (!isSignal(netlist.net(pin.net).use) || implicit_supplies.contains(pin.net.packed())))
        || (pin.special_net && !isSignal(netlist.net(pin.special_net).use))) {
      return;
    }
    const auto pin_name = spef_names.ioPinName(pin.name);
    registerStaIdentifier(pin_names, pin.name, pin_name, "block terminal");
    Pin target;
    target.set_pin_name(network.strings(), pin_name);
    target.set_full_name(network.strings(), pin_name);
    if (timing_inputs.defer_internal_network && toDirection(pin.direction) == PinDirection::kNone) {
      throw std::runtime_error("Invalid SDC port direction: " + pin.name);
    }
    target.set_direction(toDirection(pin.direction));
    if (const auto value = constants.pinValue(pin.net, pin.special_net)) {
      target.set_constant_value(*value ? TimingCaseValue::kOne : TimingCaseValue::kZero);
    }
    target.set_is_port(true);
    if (const auto anchor = eccdb::adapters::timingBlockPinLocation(physical, pin_id)) {
      target.set_x(anchor->x);
      target.set_y(anchor->y);
    } else {
      BoundsAccumulator bounds;
      physical.forEachIoPinGeometry(pin_id, {.rectangle = [&](const auto& rectangle) { bounds.add(rectangle.rectangle); },
                                            .polygon = [&](const auto& polygon) { bounds.add(polygon.points); }});
      setLocation(target, bounds, {});
    }
    network.pins().try_emplace(pin_name, std::move(target));
    io_pin_names.emplace(static_cast<uint64_t>(pin_id.packed()), pin_name);
  });

  physical.forEachRegularNet([&](const auto net_id, const auto& source) {
    if (!isSignal(source.use) || implicit_supplies.contains(net_id.packed()) || (ports_only && netlist.blockTerms(net_id).empty())) {
      return;
    }
    const auto net_name = spef_names.netName(source.name);
    registerStaIdentifier(net_names, source.name, net_name, "net");
    Net target;
    target.set_net_name(net_name);
    physical.forEachNetPin(net_id,
                           {.instance_pin = [&](const auto pin_id, const auto&, const auto&, const auto&) {
                              const auto name = instance_pin_names.find(static_cast<uint64_t>(pin_id.packed()));
                              if (name != instance_pin_names.end() && network.pins().count(name->second) != 0u) {
                                network.pins().at(name->second).set_net_name(network.strings(), net_name);
                                target.get_pin_name_list().push_back(name->second);
                              }
                            },
                            .io_pin = [&](const auto pin_id, const auto&) {
                              const auto name = io_pin_names.find(static_cast<uint64_t>(pin_id.packed()));
                              if (name != io_pin_names.end() && network.pins().count(name->second) != 0u) {
                                network.pins().at(name->second).set_net_name(network.strings(), net_name);
                                target.get_pin_name_list().push_back(name->second);
                              }
                            }});
    if (!ports_only || !target.get_pin_name_list().empty())
      network.nets().try_emplace(net_name, std::move(target));
  });

  if (ports_only) {
    // Promotion retains the SDC (including already resolved Tcl collections).
    // Only connectivity and timing domains are replaced. The source and its
    // raw libraries remain borrowed until the STA session is destroyed.
    STADM.deferSdcNetwork([&context, inputs = timing_inputs]() mutable {
      inputs.defer_internal_network = false;
      populateDatabaseFromEccdb(context, inputs);
      auto& db = STADM.getDatabase();
      ReadLiberty(db.liberty(), db.network()).checkCellReferences();
      LinkNetwork(db.network(), db.liberty(), false).link();
    });
    return;
  }

  // These overloads use only the supplied native inputs and never dereference
  // the legacy iDB data manager.
  ReadLiberty(database.liberty(), network).read(timing_inputs.liberty_libraries, STADM.getConfig().min_lib_paths);
  if (!timing_inputs.hierarchy_verilog.empty()) {
    readEccdbHierarchy(network, physical, timing_inputs.hierarchy_verilog);
  }
  // A signal and a special net can share a name. Never hide the signal section.
  const auto pinless_special = [&](std::string_view name) {
    const auto special = netlist.findSpecialNet(name);
    return special && !netlist.findRegularNet(name) && !netlist.specialNetWildcard(special)
           && netlist.instanceTerms(special).empty() && netlist.blockTerms(special).empty();
  };
  ReadParasitics(database.parasitics(), network).read(timing_inputs.spef_reader, timing_inputs.spef_path, pinless_special);
}

}  // namespace detail
}  // namespace ista

namespace eccdb::adapters {

void bindStaSource(ista::STAInterface& interface, DatabaseContext* context, ista::NativeTimingInputs inputs)
{
  if (context == nullptr) {
    interface.setDatabaseWrapper({});
    interface.setTimingInputs({});
    return;
  }

  interface.setTimingInputs(std::move(inputs));
  interface.setDatabaseWrapper([context](const ista::NativeTimingInputs& timing_inputs) {
    ista::detail::populateDatabaseFromEccdb(*context, timing_inputs);
  });
}

void refreshSizedStaInstance(const PhysicalDesignService& physical, ista::Network& network, ista::Instance& inst)
{
  const DesignInstanceId id{static_cast<DesignEntity>(inst.get_instance_id())};
  const auto& netlist = physical.design().netlistStorage();
  const auto& current = netlist.instance(id);
  // Drop linked clock/check metadata before LinkNetwork binds the new
  // Liberty cell. The topology and named pin/net records stay in place.
  ista::Instance replacement;
  replacement.set_instance_id(inst.get_instance_id());
  replacement.set_instance_name(inst.get_instance_name());
  replacement.set_cell_name(physical.master(current.master).name);
  replacement.set_is_io_cell(inst.get_is_io_cell());
  std::vector<std::pair<ista::Pin*, LibraryMasterTermId>> resolved;
  resolved.reserve(inst.get_pin_name_list().size());
  for (const auto& pin_name : inst.get_pin_name_list()) {
    auto& pin = network.pins().at(pin_name);
    const auto& name = pin.get_pin_name(network.strings());
    auto terminal = netlist.findInstanceTerm(id, name);
    if (!terminal) {
      // The full projection may have resolved a DEF spelling through SPEF.
      // A compatible swap keeps the LEF spelling on the replacement master.
      for (const auto candidate : netlist.instanceTerms(id)) {
        const auto& term = physical.library().masterTermStorage().masterTerm(netlist.instanceTerm(candidate).master_term);
        if (!ista::isSignal(term.use) || spef::removeEscapes(term.name) != name) continue;
        if (terminal) throw std::runtime_error("Ambiguous native iSTA pin after sizing: " + pin_name);
        terminal = candidate;
      }
    }
    if (!terminal) throw std::runtime_error("Missing native iSTA pin after sizing: " + pin_name);
    resolved.emplace_back(&pin, netlist.instanceTerm(terminal).master_term);
  }
  for (const auto& [pin, master_term] : resolved) {
    ista::setInstancePinLocation(*pin, physical, id, master_term, current.origin);
  }
  inst = std::move(replacement);
}

}  // namespace eccdb::adapters
