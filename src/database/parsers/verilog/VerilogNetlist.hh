// iEDA is licensed under Mulan PSL v2. See LICENSE for details.
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "VerilogTypes.hh"
#include "VerilogValue.hh"

namespace eccdb::verilog {
using NetId = uint32_t;
inline constexpr NetId zeroBit = UINT32_MAX;
inline constexpr NetId oneBit = UINT32_MAX - 1;
inline constexpr NetId xBit = UINT32_MAX - 2;
inline constexpr NetId zBit = UINT32_MAX - 3;
inline constexpr bool isConstant(NetId bit)
{
  return bit >= zBit;
}
struct Signal
{
  std::vector<NetId> bits;  // Most significant first, independent of the declaration's index direction.
  bool is_signed = false;
  bool unsized = false;
};
struct Net
{
  std::string name;
  NetType type;
  std::string scope;  // Elaborated owner; identifiers may contain literal slashes.
};
struct TopPort
{
  std::string name;
  Direction direction;
  std::optional<std::pair<int32_t, int32_t>> range;
  Signal signal;
};
struct PinConnection
{
  SourceLocation location;
  std::string name;
  Signal signal;
};
struct CellInstance
{
  SourceLocation location;
  std::string type;
  std::string name;
  std::vector<PinConnection> ports;
};
struct NetBus
{
  std::string name;
  int32_t left;
  int32_t right;
  std::vector<NetId> bits;
};
// Directed assignments remain distinct from electrical inout bindings.
struct NetConnection
{
  NetId target;
  NetId source;
  SourceLocation location;
};
struct HierarchicalPort
{
  std::string instance;
  std::string name;
  Direction direction;
  NetId net;
  // Exact elaborated ownership; escaped names may contain hierarchy separators.
  size_t leaf_begin = 0;
  size_t leaf_end = 0;
  int depth = 0;
  NetId parent_net = xBit;  // Before flattening, the actual connection in the enclosing scope.
};
struct Netlist
{
  std::string source;
  std::vector<std::string> source_files;
  std::string top;
  std::vector<Net> nets;
  std::vector<TopPort> ports;
  std::vector<CellInstance> instances;
  std::vector<NetBus> buses;
  std::vector<NetConnection> assignments;
  std::vector<NetConnection> inouts;
  std::vector<HierarchicalPort> hierarchical_ports;
};
struct Hierarchy;
struct NetlistResult
{
  std::unique_ptr<Netlist> design;
  std::vector<Diagnostic> diagnostics;
  explicit operator bool() const { return design != nullptr; }
};
// Converts already-bound scopes into connectivity. This pass does not choose
// generate branches, specialize parameters, or mutate syntax/hierarchy objects.
NetlistResult lower(const Hierarchy& hierarchy);

inline Signal resized(Signal signal, std::size_t width)
{
  if (width > BitVector::kMaxWidth || width == 0)
    throw std::invalid_argument("signal width exceeds frontend limit");
  if (signal.bits.size() > width)
    signal.bits.erase(signal.bits.begin(), signal.bits.end() - width);
  else if (signal.bits.size() < width)
    signal.bits.insert(
        signal.bits.begin(), width - signal.bits.size(),
        !signal.bits.empty() && (signal.is_signed || (signal.unsized && (signal.bits.front() == xBit || signal.bits.front() == zBit)))
            ? signal.bits.front()
            : zeroBit);
  return signal;
}

}  // namespace eccdb::verilog
