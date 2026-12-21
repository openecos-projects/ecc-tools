// SPDX-License-Identifier: MulanPSL-2.0
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <map>
#include <string>
#include <utility>
#include <random>
#include "graph/Arc.hpp"
#include "common/PathSourceType.hpp"

struct ThrowOnConstruct {
  static inline bool fail = true;
  ThrowOnConstruct() { if (fail) throw std::runtime_error("construction failed"); }
};
int main() {
  using namespace ista;
  using Old = std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>;
  ArcDelayValues compact;
  Old old;
  std::mt19937 random(89171);
  for (int i = 0; i < 10000; ++i) {
    auto mode = static_cast<AnalysisType>(random() % 3);
    auto input = static_cast<TransType>(random() % 3);
    auto output = static_cast<TransType>(random() % 3);
    switch (random() % 5) {
      case 0: compact.clear(); old.clear(); break;
      case 1: compact[mode][input].erase(output); old[mode][input].erase(output); break;
      case 2: compact[mode][input].clear(); old[mode][input].clear(); break;
      default: { double value = static_cast<int>(random() % 1000) / 32.;
        compact[mode][input][output] = value; old[mode][input][output] = value; }
    }
    assert(compact == old);
    const auto copy = compact;
    assert(copy == old);
    auto imported = ArcDelayValues(old);
    assert(imported == old);
    for (const auto& [m, edges] : copy)
      for (const auto& [in, outputs] : edges)
        for (const auto& [out, value] : outputs)
          assert(value == old.at(m).at(in).at(out));
  }
  // Sparse object payloads use the same presence/ordering semantics without
  // embedding all tag maps/waveforms. Insertion must preserve live references.
  using Tags = std::map<std::string, int>;
  using Sparse = SparseEnumTable<Tags, AnalysisType, PathSourceType, TransType>;
  using Legacy = std::map<AnalysisType, std::map<PathSourceType, std::map<TransType, Tags>>>;
  Sparse sparse;
  Legacy legacy;
  static_assert(sizeof(Sparse) == 16);
  for (int i = 0; i < 10000; ++i) {
    auto m = static_cast<AnalysisType>(random() % 3);
    auto source = static_cast<PathSourceType>(random() % 3);
    auto edge = static_cast<TransType>(random() % 3);
    const auto tag = std::to_string(random() % 5);
    switch (random() % 7) {
      case 0: sparse.clear(); legacy.clear(); break;
      case 1: sparse[m].erase(source); legacy[m].erase(source); break;
      case 2: sparse[m][source].clear(); legacy[m][source].clear(); break;
      case 3: sparse[m][source].erase(edge); legacy[m][source].erase(edge); break;
      case 4: sparse[m][source][edge].erase(tag); legacy[m][source][edge].erase(tag); break;
      default: sparse[m][source][edge][tag] = i; legacy[m][source][edge][tag] = i;
    }
    assert(sparse == legacy);
    const auto copy = sparse;
    assert(copy == legacy);
    assert(Sparse(legacy) == legacy);
    Sparse assigned; assigned = sparse; assigned = assigned;
    assert(assigned == legacy);
    auto moved = std::move(assigned);
    assert(moved == legacy && assigned.empty());
    assigned = std::move(moved);
    assert(assigned == legacy && moved.empty());
    for (const auto& [mode, sources] : copy)
      for (const auto& [kind, edges] : sources)
        for (const auto& [transition, tags] : edges)
          assert(tags == legacy.at(mode).at(kind).at(transition));
  }
  auto& stable = sparse[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise];
  const auto address = &stable;
  stable["retain"] = 42;
  for (int m = 0; m < 3; ++m) for (int source = 0; source < 3; ++source) for (int edge = 0; edge < 3; ++edge)
    sparse[static_cast<AnalysisType>(m)][static_cast<PathSourceType>(source)][static_cast<TransType>(edge)]["fill"] = 1;
  assert(&sparse[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise] == address && stable.at("retain") == 42);
  auto independent = sparse;
  independent[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise].erase("retain");
  assert(stable.at("retain") == 42);
  sparse[AnalysisType::kMin].clear();
  assert(stable.at("retain") == 42);
  SparseEnumTable<std::string, TransType> strings;
  strings[TransType::kRise] = "owned";
  auto strings_copy = strings; strings.clear();
  assert(strings_copy.at(TransType::kRise) == "owned");
  SparseEnumTable<ThrowOnConstruct, TransType> throwing;
  try { throwing[TransType::kRise]; assert(false); } catch (const std::runtime_error&) {}
  assert(throwing.empty());
  ThrowOnConstruct::fail = false;
  throwing[TransType::kRise];
  assert(throwing.contains(TransType::kRise));
  Arc arc;
  for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
    for (auto in : {TransType::kRise, TransType::kFall})
      for (auto out : {TransType::kRise, TransType::kFall}) {
        arc.update_timing_arc_delay(4, mode, in, out, 100., true);
        arc.update_timing_arc_delay(4, mode, in, out, 10., false);
        arc.update_timing_arc_delay(4, mode, in, out, -100., true);
        assert(arc.get_timing_arc_delay_map().at(4).at(mode).at(in).at(out) == 10.);
        arc.update_timing_arc_delay(4, mode, in, out, 12., false);
        assert(arc.get_timing_arc_delay_map().at(4).at(mode).at(in).at(out) == (mode == AnalysisType::kMax ? 12. : 10.));
      }
  return 0;
}
