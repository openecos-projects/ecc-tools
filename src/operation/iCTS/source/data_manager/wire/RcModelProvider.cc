// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "RcModelProvider.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <ranges>
#include <span>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ircx/itf/Reader.hpp"
#include "ircx/process/Evaluator.hpp"
#include "preroute/OpenCapTab.hpp"
#include "signoff/CapLibraryIO.hpp"
#include "signoff/CapResponse.hpp"

namespace icts {
namespace {

constexpr double kDefaultTempC = 25.0;
constexpr double kTwoSides = 2.0;
constexpr double kFfPerPf = 1000.0;
constexpr std::uint8_t kGzipMagicByte = 0x1FU;
constexpr std::size_t kShaBlockBytes = 64U;
constexpr std::size_t kShaPadLimit = 56U;
constexpr std::size_t kShaWordBytes = 4U;
constexpr std::size_t kShaScheduleStart = 16U;
constexpr std::size_t kShaRounds = 64U;
constexpr std::size_t kShaDigestWords = 8U;
constexpr std::size_t kShaLengthBytes = 8U;
constexpr std::size_t kReadBufferBytes = 16384U;
constexpr unsigned kShaRotateBits = 32U;
constexpr unsigned kShaBitsPerByte = 8U;
constexpr unsigned kShaLengthTopShift = 56U;
constexpr unsigned kShaShift24 = 24U;
constexpr unsigned kShaShift16 = 16U;
constexpr unsigned kShaShift8 = 8U;
constexpr std::size_t kShaOffset15 = 15U;
constexpr std::size_t kShaOffset16 = 16U;
constexpr std::size_t kShaOffset7 = 7U;
constexpr std::size_t kShaStateA = 0U;
constexpr std::size_t kShaStateB = 1U;
constexpr std::size_t kShaStateC = 2U;
constexpr std::size_t kShaStateD = 3U;
constexpr std::size_t kShaStateE = 4U;
constexpr std::size_t kShaStateF = 5U;
constexpr std::size_t kShaStateG = 6U;
constexpr std::size_t kShaStateH = 7U;
constexpr std::size_t kShaOffset2 = 2U;
constexpr unsigned kShaSigma0A = 2U;
constexpr unsigned kShaSigma0B = 13U;
constexpr unsigned kShaSigma0C = 22U;
constexpr unsigned kShaSigma1A = 6U;
constexpr unsigned kShaSigma1B = 11U;
constexpr unsigned kShaSigma1C = 25U;
constexpr std::array<std::uint32_t, kShaDigestWords> kShaInitState
    = {0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU, 0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U};
constexpr std::array<std::uint32_t, kShaRounds> kShaRoundConstants
    = {0x428A2F98U, 0x71374491U, 0xB5C0FBCFU, 0xE9B5DBA5U, 0x3956C25BU, 0x59F111F1U, 0x923F82A4U, 0xAB1C5ED5U, 0xD807AA98U, 0x12835B01U, 0x243185BEU,
       0x550C7DC3U, 0x72BE5D74U, 0x80DEB1FEU, 0x9BDC06A7U, 0xC19BF174U, 0xE49B69C1U, 0xEFBE4786U, 0x0FC19DC6U, 0x240CA1CCU, 0x2DE92C6FU, 0x4A7484AAU,
       0x5CB0A9DCU, 0x76F988DAU, 0x983E5152U, 0xA831C66DU, 0xB00327C8U, 0xBF597FC7U, 0xC6E00BF3U, 0xD5A79147U, 0x06CA6351U, 0x14292967U, 0x27B70A85U,
       0x2E1B2138U, 0x4D2C6DFCU, 0x53380D13U, 0x650A7354U, 0x766A0ABBU, 0x81C2C92EU, 0x92722C85U, 0xA2BFE8A1U, 0xA81A664BU, 0xC24B8B70U, 0xC76C51A3U,
       0xD192E819U, 0xD6990624U, 0xF40E3585U, 0x106AA070U, 0x19A4C116U, 0x1E376C08U, 0x2748774CU, 0x34B0BCB5U, 0x391C0CB3U, 0x4ED8AA4AU, 0x5B9CCA4FU,
       0x682E6FF3U, 0x748F82EEU, 0x78A5636FU, 0x84C87814U, 0x8CC70208U, 0x90BEFFFAU, 0xA4506CEBU, 0xBEF9A3F7U, 0xC67178F2U};
constexpr std::string_view kSignoffMagic = "IRCX_CAPTAB";

class Sha256
{
 public:
  Sha256() : state_(kShaInitState) {}
  auto update(std::span<const std::uint8_t> data) -> void
  {
    while (!data.empty()) {
      const auto take = std::min(data.size(), block_.size() - used_);
      std::ranges::copy(data.first(take), std::span(block_).subspan(used_).begin());
      data = data.subspan(take);
      used_ += take;
      bits_ += static_cast<std::uint64_t>(take) * 8U;
      if (used_ == block_.size()) {
        transform(block_);
        used_ = 0U;
      }
    }
  }
  auto finish() -> std::string
  {
    block_[used_++] = 0x80U;
    if (used_ > kShaPadLimit) {
      std::ranges::fill(std::span(block_).subspan(used_), 0U);
      transform(block_);
      used_ = 0U;
    }
    std::ranges::fill(std::span(block_).subspan(used_, kShaPadLimit - used_), 0U);
    for (std::size_t i = 0U; i < kShaLengthBytes; ++i) {
      block_[kShaPadLimit + i] = static_cast<std::uint8_t>(bits_ >> (kShaLengthTopShift - kShaBitsPerByte * i));
    }
    transform(block_);
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (const auto word : state_)
      out << std::setw(8) << word;
    return out.str();
  }

 private:
  static auto rotr(std::uint32_t x, unsigned n) -> std::uint32_t { return (x >> n) | (x << (kShaRotateBits - n)); }
  auto transform(const std::array<std::uint8_t, kShaBlockBytes>& data) -> void
  {
    std::array<std::uint32_t, kShaRounds> words{};
    for (std::size_t i = 0U; i < kShaScheduleStart; ++i) {
      words[i] = (static_cast<std::uint32_t>(data[kShaWordBytes * i]) << kShaShift24)
                 | (static_cast<std::uint32_t>(data[kShaWordBytes * i + 1U]) << kShaShift16)
                 | (static_cast<std::uint32_t>(data[kShaWordBytes * i + 2U]) << kShaShift8) | data[kShaWordBytes * i + 3U];
    }
    for (std::size_t i = kShaScheduleStart; i < kShaRounds; ++i) {
      const auto s0 = rotr(words[i - kShaOffset15], 7U) ^ rotr(words[i - kShaOffset15], 18U) ^ (words[i - kShaOffset15] >> 3U);
      const auto s1 = rotr(words[i - kShaOffset2], 17U) ^ rotr(words[i - kShaOffset2], 19U) ^ (words[i - kShaOffset2] >> 10U);
      words[i] = words[i - kShaOffset16] + s0 + words[i - kShaOffset7] + s1;
    }
    auto a = state_[kShaStateA], b = state_[kShaStateB], c = state_[kShaStateC], d = state_[kShaStateD], e = state_[kShaStateE], f = state_[kShaStateF],
         g = state_[kShaStateG], h = state_[kShaStateH];
    for (std::size_t i = 0U; i < kShaRounds; ++i) {
      const auto s1 = rotr(e, kShaSigma1A) ^ rotr(e, kShaSigma1B) ^ rotr(e, kShaSigma1C);
      const auto ch = (e & f) ^ ((~e) & g);
      const auto t1 = h + s1 + ch + kShaRoundConstants[i] + words[i];
      const auto s0 = rotr(a, kShaSigma0A) ^ rotr(a, kShaSigma0B) ^ rotr(a, kShaSigma0C);
      const auto maj = (a & b) ^ (a & c) ^ (b & c);
      const auto t2 = s0 + maj;
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    state_[kShaStateA] += a;
    state_[kShaStateB] += b;
    state_[kShaStateC] += c;
    state_[kShaStateD] += d;
    state_[kShaStateE] += e;
    state_[kShaStateF] += f;
    state_[kShaStateG] += g;
    state_[kShaStateH] += h;
  }
  std::array<std::uint8_t, kShaBlockBytes> block_{};
  std::size_t used_ = 0U;
  std::uint64_t bits_ = 0U;
  std::array<std::uint32_t, kShaDigestWords> state_{};
};

auto fileSha256(const std::string& path) -> std::string
{
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("cannot open RC artifact: " + path);
  Sha256 sha;
  std::array<char, kReadBufferBytes> chars{};
  std::array<std::uint8_t, kReadBufferBytes> bytes{};
  while (in) {
    in.read(chars.data(), static_cast<std::streamsize>(chars.size()));
    const auto count = static_cast<std::size_t>(in.gcount());
    for (std::size_t i = 0U; i < count; ++i)
      bytes[i] = static_cast<std::uint8_t>(static_cast<unsigned char>(chars[i]));
    sha.update(std::span<const std::uint8_t>(bytes.data(), count));
  }
  return sha.finish();
}
auto finite(double value, const char* what) -> double
{
  if (!std::isfinite(value) || value < 0.0)
    throw std::runtime_error(std::string("non-finite or negative RC value: ") + what);
  return value;
}
auto plate(PlateContext context) -> opencaptab::PlateCfg
{
  switch (context) {
    case PlateContext::kBelow:
      return opencaptab::PlateCfg::kBelow;
    case PlateContext::kAbove:
      return opencaptab::PlateCfg::kAbove;
    case PlateContext::kBoth:
      return opencaptab::PlateCfg::kBoth;
    default:
      return opencaptab::PlateCfg::kOpen;
  }
}
auto requireFile(const std::string& path) -> void
{
  if (path.empty() || !std::filesystem::is_regular_file(path))
    throw std::runtime_error("configured RC artifact is missing: " + path);
}
using LayerMap = std::unordered_map<std::string, std::string>;
struct LayerMaps
{
  LayerMap metal;
  LayerMap via;
};
auto readLayerMap(const std::string& path) -> LayerMaps
{
  if (path.empty())
    return {};
  requireFile(path);
  std::ifstream in(path);
  LayerMaps result;
  enum class Section
  {
    kNone,
    kMetal,
    kVia
  } section = Section::kNone;
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ss(line);
    std::string first, second;
    if (!(ss >> first))
      continue;
    if (first == "conducting_layers") {
      section = Section::kMetal;
      continue;
    }
    if (first == "via_layers") {
      section = Section::kVia;
      continue;
    }
    if (first == "marker_layers" || first == "remove_layers") {
      section = Section::kNone;
      continue;
    }
    if (section == Section::kNone || !(ss >> second))
      continue;
    auto& map = section == Section::kMetal ? result.metal : result.via;
    if (!map.emplace(first, second).second)
      throw std::runtime_error("ambiguous layer map entry for " + first);
  }
  for (const auto& entry : result.metal) {
    if (result.via.contains(entry.first))
      throw std::runtime_error("ambiguous source layer in conducting_layers and via_layers: " + entry.first);
  }
  return result;
}
auto mappedLayer(const LayerMap& map, std::string_view name) -> std::string
{
  const auto it = map.find(std::string(name));
  return it == map.end() ? std::string(name) : it->second;
}
auto signoffContext(const ircx::signoff::CapLibrary& library, std::uint16_t layer, PlateContext plate) -> ircx::signoff::ContextId
{
  ircx::signoff::ContextId context{.master = layer,
                                   .lower = layer == 0U ? ircx::signoff::ContextId::kSubstrate : static_cast<std::uint16_t>(layer - 1U),
                                   .upper = layer + 1U < library.layers.size() ? static_cast<std::uint16_t>(layer + 1U) : ircx::signoff::ContextId::kOpen};
  if (plate == PlateContext::kOpen || plate == PlateContext::kAbove) {
    context.lower = ircx::signoff::ContextId::kSubstrate;
  }
  if (plate == PlateContext::kOpen || plate == PlateContext::kBelow) {
    context.upper = ircx::signoff::ContextId::kOpen;
  }
  return context;
}
auto signoffAxisOutside(const ircx::signoff::CapLibrary& library, const ircx::signoff::TensorTable& tensor, std::size_t dimension, double value) -> bool
{
  const auto& knots = library.axes[tensor.axis_ids[dimension]].knots;
  return value < knots.front() || value > knots.back();
}
auto signoffBaseQuery(const ircx::signoff::CapLibrary& library, const ircx::signoff::ContextId& context, const WireQuery& q,
                      std::atomic<std::size_t>& clamp_count) -> ircx::signoff::BaseQuery
{
  const auto is_base_tensor = [](const ircx::signoff::TensorTable& tensor) -> bool {
    return tensor.kind == ircx::signoff::ResponseKind::kIsolated || tensor.kind == ircx::signoff::ResponseKind::kLateralSide
           || tensor.kind == ircx::signoff::ResponseKind::kLateralInteraction;
  };
  const bool width_clamped = std::ranges::any_of(library.tensors, [&](const auto& tensor) -> bool {
    return tensor.context == context && is_base_tensor(tensor) && signoffAxisOutside(library, tensor, 0U, q.width_um);
  });
  if (width_clamped)
    ++clamp_count;
  const bool has_spacing = std::isfinite(q.spacing_um) && q.spacing_um > 0.0;
  const bool spacing_clamped
      = has_spacing && (q.spacing_um > library.header.lateral_window_um || std::ranges::any_of(library.tensors, [&](const auto& tensor) -> bool {
                          if (tensor.context != context
                              || (tensor.kind != ircx::signoff::ResponseKind::kLateralSide && tensor.kind != ircx::signoff::ResponseKind::kLateralInteraction))
                            return false;
                          for (const std::size_t dimension : {std::size_t{1U}, std::size_t{3U}}) {
                            if (dimension < tensor.dims() && signoffAxisOutside(library, tensor, dimension, q.spacing_um))
                              return true;
                          }
                          return false;
                        }));
  if (spacing_clamped)
    ++clamp_count;
  const auto neighbor = has_spacing ? std::optional<ircx::signoff::LateralNeighbor>{{q.width_um, q.spacing_um}} : std::nullopt;
  return {.context = context, .master_width_um = q.width_um, .left = neighbor, .right = neighbor};
}

struct ProviderCache
{
  std::mutex mutex;
  std::map<std::string, std::weak_ptr<const RcModelProvider>> entries;
  std::size_t resident_bytes = 0;
};

auto providerCache() -> ProviderCache&
{
  static ProviderCache cache;
  return cache;
}

auto cacheKey(const RcModelOptions& options, const std::string& path) -> std::string
{
  (void) path;
  std::ostringstream key;
  const auto appendArtifact = [&key](std::string_view name, const std::string& artifact) -> void {
    if (artifact.empty())
      return;
    requireFile(artifact);
    key << name << '=' << std::filesystem::weakly_canonical(artifact).string() << ':' << fileSha256(artifact) << '|';
  };
  appendArtifact("captab", options.captab_file);
  appendArtifact("itf", options.itf_file);
  appendArtifact("layer_map", options.layer_map_file);
  key << "corner=" << options.corner << "|temperature=";
  if (options.temperature_c.has_value()) {
    key << std::setprecision(std::numeric_limits<double>::max_digits10) << options.temperature_c.value();
  } else {
    key << "none";
  }
  return key.str();
}

class CaptabProvider final : public RcModelProvider
{
 public:
  explicit CaptabProvider(const RcModelOptions& options) : layer_map_(readLayerMap(options.layer_map_file))
  {
    const auto started = std::chrono::steady_clock::now();
    if ((options.temperature_c.has_value() && !std::isfinite(options.temperature_c.value())) || options.corner.empty() || options.cache_budget_bytes == 0U)
      throw std::runtime_error("invalid RC corner or cache budget");
    requireFile(options.captab_file);
    report_.artifact_path = options.captab_file;
    report_.artifact_sha256 = fileSha256(options.captab_file);
    report_.corner = options.corner;
    report_.bytes_resident = std::filesystem::file_size(options.captab_file);
    std::ifstream in(options.captab_file, std::ios::binary);
    std::array<char, 16> magic{};
    in.read(magic.data(), magic.size());
    in.close();
    if (std::string_view(magic.data(), kSignoffMagic.size()) == kSignoffMagic || static_cast<unsigned char>(magic[0]) == kGzipMagicByte) {
      if (options.itf_file.empty())
        throw std::runtime_error("IRCX_CAPTAB requires a paired itf_file for resistance evaluation");
      library_ = ircx::signoff::readCapLibraryFile(options.captab_file);
      requireFile(options.itf_file);
      const auto parsed_itf = ircx::itf::readFile(options.itf_file);
      if (!parsed_itf)
        throw std::runtime_error("paired ITF parse failed for signoff IRCX_CAPTAB");
      if (!parsed_itf.technology.has_value())
        throw std::runtime_error("paired ITF has no technology section");
      technology_ = parsed_itf.technology.value();
      report_.selected_provider = "captab_signoff";
      report_.process_fingerprint = library_.header.process_fingerprint;
    } else {
      tab_ = opencaptab::OpenCapTab::load(options.captab_file);
      report_.selected_provider = "captab_open";
      report_.process_fingerprint = tab_.value().process();
    }
    if (options.temperature_c.has_value())
      corner_.temperature_c = options.temperature_c.value();
    else if (tab_.has_value())
      corner_.temperature_c = tab_->corner_temp_c();
    else
      corner_.temperature_c = kDefaultTempC;
    corner_.name = options.corner;
    corner_.process_fingerprint = report_.process_fingerprint;
    if (!options.captab_file.empty() && report_.bytes_resident > options.cache_budget_bytes)
      throw std::runtime_error("RC artifact exceeds provider cache budget");
    report_.load_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  }
  auto corner() const -> const RcCornerId& override { return corner_; }
  auto queryWire(const WireQuery& q) const -> std::optional<WireRc> override
  {
    if (!std::isfinite(q.width_um) || q.width_um <= 0.0 || !std::isfinite(q.length_um) || q.length_um < 0.0 || std::isnan(q.spacing_um) || q.spacing_um < 0.0
        || q.layer_name.empty())
      throw std::invalid_argument("invalid wire RC query geometry");
    if (tab_.has_value())
      return queryOpenCapTabWire(tab_.value(), q);
    return querySignoffLibraryWire(q);
  }
  auto queryVia(const ViaQuery& q) const -> std::optional<ViaRc> override
  {
    if (!std::isfinite(q.width_um) || q.width_um < 0.0 || !std::isfinite(q.length_um) || q.length_um < 0.0)
      throw std::invalid_argument("invalid via RC query geometry");
    if (!tab_.has_value()) {
      if (q.width_um <= 0.0 || q.length_um <= 0.0)
        throw std::invalid_argument("signoff via RC query requires positive geometry");
      if (!technology_.has_value())
        return std::nullopt;
      const auto& technology = technology_.value();
      const auto via_name = mappedLayer(layer_map_.via, q.via_name);
      const auto bottom = mappedLayer(layer_map_.metal, q.bottom_layer);
      const auto top = mappedLayer(layer_map_.metal, q.top_layer);
      const auto it = std::ranges::find_if(technology.vias,
                                           [&](const auto& via) -> bool { return via.name == via_name || (via.from_layer == bottom && via.to_layer == top); });
      if (it == technology_->vias.end())
        return std::nullopt;
      const auto resistance = ircx::process::evaluateViaResistance(*it, q.width_um, q.length_um, corner_.temperature_c, it->temperature.nominal_c);
      if (!resistance.value.has_value())
        throw std::runtime_error("paired ITF via resistance evaluation failed for " + it->name);
      return ViaRc{finite(resistance.value.value(), "signoff ITF via resistance"), 0.0};
    }
    const auto via_name = mappedLayer(layer_map_.via, q.via_name);
    const auto bottom = mappedLayer(layer_map_.metal, q.bottom_layer);
    const auto top = mappedLayer(layer_map_.metal, q.top_layer);
    for (const auto& via : tab_.value().vias()) {
      if (via.name == via_name || (via.from_layer == bottom && via.to_layer == top)) {
        const auto rc = tab_.value().via_rc(via.name, corner_.temperature_c);
        return ViaRc{finite(rc.first, "via resistance"), finite(rc.second / kFfPerPf, "via capacitance")};
      }
    }
    return std::nullopt;
  }
  auto queryOpenCapTabWire(const opencaptab::OpenCapTab& table, const WireQuery& q) const -> std::optional<WireRc>
  {
    const auto layer_name = table.has_metal(q.layer_name) ? q.layer_name : mappedLayer(layer_map_.metal, q.layer_name);
    if (!table.has_metal(layer_name))
      return std::nullopt;
    const auto& metal = table.metal(layer_name);
    const double effective_width = q.width_um - kTwoSides * metal.r_etch_um;
    if (!std::isfinite(effective_width) || effective_width <= 0.0)
      throw std::runtime_error("RC query width is below the etch allowance for layer " + layer_name);
    const auto& grid = table.preroute_tables().at(layer_name);
    if (q.width_um < grid.widths_um.front() || q.width_um > grid.widths_um.back())
      ++clamp_count_;
    if (std::isfinite(q.spacing_um) && q.spacing_um > 0.0) {
      const double inverse_spacing = 1.0 / q.spacing_um;
      if (inverse_spacing < grid.inv_spaces.front() || inverse_spacing > grid.inv_spaces.back())
        ++clamp_count_;
    }
    const double spacing = q.spacing_um > 0.0 ? q.spacing_um : std::numeric_limits<double>::infinity();
    const auto values = table.query_plate(layer_name, plate(q.plate), q.width_um, spacing);
    const auto resistance = table.wire_resistance_per_um(layer_name, q.width_um, corner_.temperature_c) * q.length_um;
    const double scale = q.length_um / kFfPerPf;
    return WireRc{finite(resistance, "open captab resistance"),
                  finite(values.c_ground * scale, "open captab ground capacitance"),
                  finite(values.c_below * scale, "open captab below capacitance"),
                  finite(values.c_above * scale, "open captab above capacitance"),
                  finite(kTwoSides * values.c_lateral * scale, "open captab lateral capacitance"),
                  finite(values.c_total * scale, "open captab physical capacitance"),
                  finite((values.c_total + kTwoSides * values.c_lateral) * scale, "open captab timing capacitance")};
  }

  auto querySignoffLibraryWire(const WireQuery& q) const -> std::optional<WireRc>
  {
    const auto mapped_name = mappedLayer(layer_map_.metal, q.layer_name);
    auto layer_index = library_.layerIndex(q.layer_name);
    if (!layer_index.has_value())
      layer_index = library_.layerIndex(mapped_name);
    if (!layer_index.has_value() || !technology_.has_value())
      return std::nullopt;
    const auto context = signoffContext(library_, layer_index.value(), q.plate);
    const auto base_query = signoffBaseQuery(library_, context, q, clamp_count_);
    const auto base = ircx::signoff::evaluateBase(library_, base_query);
    if (base.status != ircx::signoff::QueryStatus::kOk)
      return std::nullopt;

    const auto process_name = mappedLayer(layer_map_.metal, q.layer_name);
    const auto conductor = std::ranges::find(technology_->conductors, process_name, [](const auto& item) -> std::string_view { return item.name; });
    if (conductor == technology_->conductors.end())
      throw std::runtime_error("paired ITF has no conductor for " + q.layer_name);
    const double spacing = std::isfinite(q.spacing_um) && q.spacing_um > 0.0 ? q.spacing_um : conductor->smin;
    const ircx::process::WireGeometryQuery geometry{.width = q.width_um, .lower_spacing = spacing, .upper_spacing = spacing};
    const auto resistance = ircx::process::evaluateWireResistance(*conductor, geometry, q.length_um, corner_.temperature_c, conductor->temperature.nominal_c);
    if (!resistance.value.has_value())
      throw std::runtime_error("paired ITF resistance evaluation failed for " + q.layer_name);

    const double scale = q.length_um / kFfPerPf;
    const double ground = finite(base.c_ref * scale, "signoff ground capacitance");
    const double below = finite(base.c_below * scale, "signoff below capacitance");
    const double above = finite(base.c_above * scale, "signoff above capacitance");
    const double lateral = finite((base.c_left + base.c_right) * scale, "signoff lateral capacitance");
    const double physical = finite(ground + below + above + lateral, "signoff physical capacitance");
    const double timing = finite(ground + below + above + kTwoSides * lateral, "signoff timing capacitance");
    return WireRc{finite(resistance.value.value(), "signoff ITF resistance"), ground, below, above, lateral, physical, timing};
  }

  auto report() const -> const CalibrationReport& override
  {
    report_.clamp_count = clamp_count_.load();
    return report_;
  }

 private:
  LayerMaps layer_map_;
  std::optional<opencaptab::OpenCapTab> tab_;
  ircx::signoff::CapLibrary library_{};
  std::optional<ircx::itf::Technology> technology_;
  RcCornerId corner_;
  mutable CalibrationReport report_;
  mutable std::atomic<std::size_t> clamp_count_{0};
};

class ItfCalibratedProvider final : public RcModelProvider
{
 public:
  explicit ItfCalibratedProvider(const RcModelOptions& options) : layer_map_(readLayerMap(options.layer_map_file))
  {
    const auto started = std::chrono::steady_clock::now();
    if ((options.temperature_c.has_value() && !std::isfinite(options.temperature_c.value())) || options.corner.empty() || options.cache_budget_bytes == 0U)
      throw std::runtime_error("invalid RC corner or cache budget");
    requireFile(options.itf_file);
    report_.artifact_path = options.itf_file;
    report_.artifact_sha256 = fileSha256(options.itf_file);
    report_.corner = options.corner;
    report_.bytes_resident = std::filesystem::file_size(options.itf_file);
    const auto parsed = ircx::itf::readFile(options.itf_file);
    if (!parsed) {
      std::string diagnostic = "ITF parse failed for " + options.itf_file;
      if (!parsed.diagnostics.empty())
        diagnostic += ": " + parsed.diagnostics.front().message + " at line " + std::to_string(parsed.diagnostics.front().begin.line) + ", column "
                      + std::to_string(parsed.diagnostics.front().begin.column);
      throw std::runtime_error(diagnostic);
    }
    if (!parsed.technology.has_value())
      throw std::runtime_error("ITF parse returned no technology section");
    technology_ = parsed.technology.value();
    report_.selected_provider = "itf_calibrated";
    report_.process_fingerprint = report_.artifact_sha256;
    corner_ = {options.corner, options.temperature_c.value_or(technology_.globals.temperature_c), report_.process_fingerprint};
    report_.load_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  }
  auto corner() const -> const RcCornerId& override { return corner_; }
  auto queryWire(const WireQuery& q) const -> std::optional<WireRc> override
  {
    if (!std::isfinite(q.width_um) || q.width_um <= 0.0 || !std::isfinite(q.length_um) || q.length_um < 0.0 || std::isnan(q.spacing_um) || q.spacing_um < 0.0)
      throw std::invalid_argument("invalid ITF wire query geometry");
    const auto direct = std::ranges::find(technology_.conductors, q.layer_name, [](const auto& c) -> std::string_view { return c.name; });
    const auto layer_name = direct == technology_.conductors.end() ? mappedLayer(layer_map_.metal, q.layer_name) : q.layer_name;
    const auto it = std::ranges::find(technology_.conductors, layer_name, [](const auto& c) -> std::string_view { return c.name; });
    if (it == technology_.conductors.end())
      return std::nullopt;
    const double spacing = std::isfinite(q.spacing_um) && q.spacing_um > 0.0 ? q.spacing_um : it->smin;
    ircx::process::WireGeometryQuery geometry{.width = q.width_um, .lower_spacing = spacing, .upper_spacing = spacing};
    const auto resistance = ircx::process::evaluateWireResistance(*it, geometry, q.length_um, corner_.temperature_c, it->temperature.nominal_c);
    double evaluated_resistance = 0.0;
    if (resistance) {
      evaluated_resistance = *resistance;
    } else if (it->sheet_resistance > 0.0) {
      evaluated_resistance = it->sheet_resistance * q.length_um / q.width_um;
    }
    if (!std::isfinite(evaluated_resistance) || evaluated_resistance <= 0.0)
      throw std::runtime_error("ITF wire resistance evaluation failed for " + q.layer_name);
    const double cap = std::max(0.0, q.length_um * q.width_um * 8.854187817e-6 * (it->bottom_dielectric_er.value_or(1.0))
                                         / std::max(1.0e-6, it->bottom_dielectric_thickness.value_or(1.0)));
    const double finite_cap = finite(cap, "ITF wire capacitance");
    return WireRc{finite(evaluated_resistance, "ITF resistance"), finite_cap, 0.0, 0.0, 0.0, finite_cap, finite_cap};
  }
  auto queryVia(const ViaQuery& q) const -> std::optional<ViaRc> override
  {
    if (!std::isfinite(q.width_um) || q.width_um <= 0.0 || !std::isfinite(q.length_um) || q.length_um <= 0.0)
      throw std::invalid_argument("invalid ITF via query geometry");
    const auto via_name = mappedLayer(layer_map_.via, q.via_name);
    const auto bottom = mappedLayer(layer_map_.metal, q.bottom_layer);
    const auto top = mappedLayer(layer_map_.metal, q.top_layer);
    const auto it = std::ranges::find_if(technology_.vias,
                                         [&](const auto& via) -> bool { return via.name == via_name || (via.from_layer == bottom && via.to_layer == top); });
    if (it == technology_.vias.end())
      return std::nullopt;
    const auto resistance = ircx::process::evaluateViaResistance(*it, q.width_um, q.length_um, corner_.temperature_c, it->temperature.nominal_c);
    if (!resistance)
      throw std::runtime_error("ITF via resistance evaluation failed for " + it->name);
    return ViaRc{finite(*resistance, "ITF via resistance"), 0.0};
  }
  auto report() const -> const CalibrationReport& override { return report_; }

 private:
  LayerMaps layer_map_;
  ircx::itf::Technology technology_;
  RcCornerId corner_;
  CalibrationReport report_;
};
class LefFallbackProvider final : public RcModelProvider
{
 public:
  explicit LefFallbackProvider(const RcModelOptions& options) : layers_(options.lef_layers), vias_(options.lef_vias)
  {
    corner_ = {options.corner, options.temperature_c.value_or(kDefaultTempC), "lef"};
    report_.selected_provider = "lef_fallback";
    report_.corner = options.corner;
    report_.process_fingerprint = "lef";
  }
  auto corner() const -> const RcCornerId& override { return corner_; }
  auto queryWire(const WireQuery& query) const -> std::optional<WireRc> override
  {
    if (!std::isfinite(query.width_um) || query.width_um <= 0.0 || !std::isfinite(query.length_um) || query.length_um < 0.0 || std::isnan(query.spacing_um)
        || query.spacing_um < 0.0)
      throw std::invalid_argument("invalid LEF wire query geometry");
    const auto it = std::ranges::find(layers_, query.layer_name, [](const LefLayerScalar& layer) -> std::string_view { return layer.name; });
    if (it == layers_.end())
      return std::nullopt;
    if (!std::isfinite(it->sheet_resistance_ohm) || it->sheet_resistance_ohm < 0.0 || !std::isfinite(it->area_cap_pf_per_um2) || it->area_cap_pf_per_um2 < 0.0
        || !std::isfinite(it->edge_cap_pf_per_um) || it->edge_cap_pf_per_um < 0.0)
      throw std::runtime_error("invalid LEF scalar for layer " + it->name);
    const double resistance = it->sheet_resistance_ohm * query.length_um / query.width_um;
    const double capacitance = it->area_cap_pf_per_um2 * query.width_um * query.length_um + kTwoSides * it->edge_cap_pf_per_um * query.length_um;
    const double finite_capacitance = finite(capacitance, "LEF wire capacitance");
    return WireRc{finite(resistance, "LEF wire resistance"), finite_capacitance, 0.0, 0.0, 0.0, finite_capacitance, finite_capacitance};
  }
  auto queryVia(const ViaQuery& query) const -> std::optional<ViaRc> override
  {
    if (!std::isfinite(query.width_um) || query.width_um < 0.0 || !std::isfinite(query.length_um) || query.length_um < 0.0)
      throw std::invalid_argument("invalid LEF via query geometry");
    const auto it = std::ranges::find_if(vias_, [&](const LefViaScalar& via) -> bool {
      return via.name == query.via_name || (via.bottom_layer == query.bottom_layer && via.top_layer == query.top_layer);
    });
    if (it == vias_.end())
      return std::nullopt;
    if (!std::isfinite(it->resistance_ohm) || it->resistance_ohm < 0.0)
      throw std::runtime_error("invalid LEF scalar for via " + it->name);
    return ViaRc{finite(it->resistance_ohm, "LEF via resistance"), 0.0};
  }
  auto report() const -> const CalibrationReport& override { return report_; }

 private:
  std::vector<LefLayerScalar> layers_;
  std::vector<LefViaScalar> vias_;
  RcCornerId corner_;
  CalibrationReport report_;
};
}  // namespace

auto RcModelProvider::hasExternalArtifact(const RcModelOptions& options) -> bool
{
  return !options.captab_file.empty() || !options.itf_file.empty();
}
auto RcModelProvider::sha256ForTest(std::string_view text) -> std::string
{
  Sha256 sha;
  std::vector<std::uint8_t> bytes(text.size());
  std::ranges::transform(text, bytes.begin(), [](char value) -> std::uint8_t { return static_cast<std::uint8_t>(static_cast<unsigned char>(value)); });
  sha.update(bytes);
  return sha.finish();
}
auto RcModelProvider::create(const RcModelOptions& options) -> std::shared_ptr<const RcModelProvider>
{
  if (!options.captab_file.empty() || !options.itf_file.empty()) {
    const auto path = options.captab_file.empty() ? options.itf_file : options.captab_file;
    requireFile(path);
    const auto key = cacheKey(options, path);
    auto& cache = providerCache();
    {
      std::scoped_lock lock(cache.mutex);
      if (const auto it = cache.entries.find(key); it != cache.entries.end()) {
        if (auto cached = it->second.lock())
          return cached;
        cache.entries.erase(it);
      }
    }
    std::shared_ptr<const RcModelProvider> provider;
    if (!options.captab_file.empty())
      provider = std::make_shared<CaptabProvider>(options);
    else
      provider = std::make_shared<ItfCalibratedProvider>(options);
    {
      std::scoped_lock lock(cache.mutex);
      cache.resident_bytes = 0;
      for (auto it = cache.entries.begin(); it != cache.entries.end();) {
        if (auto live = it->second.lock()) {
          cache.resident_bytes += live->report().bytes_resident;
          ++it;
        } else {
          it = cache.entries.erase(it);
        }
      }
      if (cache.resident_bytes + std::filesystem::file_size(path) > options.cache_budget_bytes)
        throw std::runtime_error("RC provider cache budget exceeded by live artifacts");
      cache.entries[key] = provider;
      cache.resident_bytes += provider->report().bytes_resident;
    }
    return provider;
  }
  return std::make_shared<LefFallbackProvider>(options);
}
}  // namespace icts
