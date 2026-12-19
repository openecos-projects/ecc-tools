// SPDX-License-Identifier: MulanPSL-2.0
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

#include "TransitionFilter.hpp"

namespace {
bool counting = false;
std::size_t allocations = 0;
void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}
}  // namespace

void* operator new(std::size_t bytes)
{
  if (counting)
    ++allocations;
  if (void* result = std::malloc(bytes == 0 ? 1 : bytes))
    return result;
  throw std::bad_alloc();
}
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }

int main()
{
  using namespace ista;
  Network network;
  SimValues values;
  const std::string name = std::string(256, 'x') + ":PAD";
  network.pins()[name].set_direction(PinDirection::kInout);
  values.setValue(name, TimingCaseValue::kFall);
  values.setValue(name, TimingCaseValue::kRise, true);
  // A substring view is deliberately not NUL-terminated at the pin boundary.
  const std::string buffer = name + "suffix";
  const std::string_view view(buffer.data(), name.size());
  counting = true;
  const auto found = network.pins().find(view);
  const bool receiver_rise = allowsTransition(network, values, view, TransType::kRise, false);
  const bool receiver_fall = allowsTransition(network, values, view, TransType::kFall, false);
  const bool driver_rise = allowsTransition(network, values, view, TransType::kRise, true);
  const bool driver_fall = allowsTransition(network, values, view, TransType::kFall, true);
  counting = false;
  require(found != network.pins().end(), "substring pin lookup failed");
  require(!receiver_rise && receiver_fall && driver_rise && !driver_fall, "inout receiver/driver values aliased");
  require(allocations == 0, "pin transition queries allocated hierarchical names");
  network.pins()[name].set_direction(PinDirection::kOutput);
  require(!allowsTransition(network, values, view, TransType::kRise, true), "ordinary output used independent driver value");
  require(allowsTransition(network, values, view, TransType::kFall, true), "ordinary output lost receiver value");
  network.pins()[name].set_direction(PinDirection::kInout);
  values.clear();
  values.setValue(name, TimingCaseValue::kZero);
  require(!allowsTransition(network, values, view, TransType::kRise, false), "constant receiver allowed transition");
  require(allowsTransition(network, values, view, TransType::kRise, true), "unknown inout driver fell back to constant receiver");
  require(allowsTransition(network, values, "missing", TransType::kFall, true), "missing pin fallback changed");
  Network copy = network;
  network.pins().clear();
  require(copy.pins().contains(view), "copied network borrowed original pin names");
}
