// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "CapLibraryIO.hpp"

#include <zlib.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace ircx::cap_v2 {
namespace {

constexpr std::size_t kMaxSerializedBytes = 512ULL * 1024ULL * 1024ULL;
constexpr std::uint32_t kMaxStringBytes = 65536u;
constexpr std::uint32_t kMaxRecordCount = 10000000u;

class ByteWriter
{
 public:
  std::string& buffer() { return buf_; }
  const std::string& buffer() const { return buf_; }

  void writeBytes(const void* data, std::size_t n)
  {
    buf_.append(static_cast<const char*>(data), n);
  }
  void writeU8(std::uint8_t v) { buf_.push_back(static_cast<char>(v)); }
  void writeU16(std::uint16_t v)
  {
    std::uint8_t b[2] = {static_cast<std::uint8_t>(v & 0xFFu), static_cast<std::uint8_t>((v >> 8) & 0xFFu)};
    writeBytes(b, 2);
  }
  void writeU32(std::uint32_t v)
  {
    std::uint8_t b[4] = {static_cast<std::uint8_t>(v & 0xFFu), static_cast<std::uint8_t>((v >> 8) & 0xFFu),
                         static_cast<std::uint8_t>((v >> 16) & 0xFFu), static_cast<std::uint8_t>((v >> 24) & 0xFFu)};
    writeBytes(b, 4);
  }
  void writeU64(std::uint64_t v)
  {
    std::uint8_t b[8];
    for (int i = 0; i < 8; ++i) {
      b[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu);
    }
    writeBytes(b, 8);
  }
  void writeF32(float v) { writeU32(std::bit_cast<std::uint32_t>(v)); }
  void writeF64(double v) { writeU64(std::bit_cast<std::uint64_t>(v)); }
  void writeString(const std::string& s)
  {
    if (s.size() > kMaxStringBytes) {
      throw std::runtime_error("cap_v2::CapLibraryIO: string exceeds serialization limit");
    }
    writeU32(static_cast<std::uint32_t>(s.size()));
    if (!s.empty()) {
      writeBytes(s.data(), s.size());
    }
  }
  void writeContext(const ContextId& c)
  {
    writeU16(c.master);
    writeU16(c.lower);
    writeU16(c.upper);
    writeU16(c.other);
    writeU16(c.screen1);
    writeU16(c.screen2);
  }

 private:
  std::string buf_;
};

class ByteReader
{
 public:
  ByteReader(const char* data, std::size_t size) : data_(data), size_(size) {}

  std::size_t remaining() const { return size_ - pos_; }

  void readBytes(void* out, std::size_t n)
  {
    if (n > remaining()) {
      throw std::runtime_error("cap_v2::CapLibraryIO: unexpected end of binary stream");
    }
    std::memcpy(out, data_ + pos_, n);
    pos_ += n;
  }
  std::uint8_t readU8()
  {
    std::uint8_t v = 0;
    readBytes(&v, 1);
    return v;
  }
  std::uint16_t readU16()
  {
    std::uint8_t b[2]{};
    readBytes(b, 2);
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[0]) | (static_cast<std::uint16_t>(b[1]) << 8));
  }
  std::uint32_t readU32()
  {
    std::uint8_t b[4]{};
    readBytes(b, 4);
    return static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8) |
           (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
  }
  std::uint64_t readU64()
  {
    std::uint8_t b[8]{};
    readBytes(b, 8);
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
      v |= static_cast<std::uint64_t>(b[i]) << (8 * i);
    }
    return v;
  }
  float readF32() { return std::bit_cast<float>(readU32()); }
  double readF64() { return std::bit_cast<double>(readU64()); }
  std::string readString()
  {
    const std::uint32_t len = readU32();
    if (len > kMaxStringBytes || len > remaining()) {
      throw std::runtime_error("cap_v2::CapLibraryIO: invalid string length");
    }
    std::string s(len, '\0');
    if (len > 0) {
      readBytes(s.data(), len);
    }
    return s;
  }
  ContextId readContext()
  {
    ContextId c;
    c.master = readU16();
    c.lower = readU16();
    c.upper = readU16();
    c.other = readU16();
    c.screen1 = readU16();
    c.screen2 = readU16();
    return c;
  }

 private:
  const char* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t pos_ = 0;
};

std::uint32_t computeCrc32(const char* data, std::size_t size)
{
  uLong crc = crc32(0L, Z_NULL, 0);
  std::size_t offset = 0;
  while (offset < size) {
    const std::size_t chunk = std::min<std::size_t>(size - offset, 1ULL << 28);
    crc = crc32(crc, reinterpret_cast<const Bytef*>(data + offset), static_cast<uInt>(chunk));
    offset += chunk;
  }
  return static_cast<std::uint32_t>(crc);
}

std::string gzipCompress(const std::string& input)
{
  z_stream zs{};
  if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    throw std::runtime_error("cap_v2::CapLibraryIO: deflateInit2 failed");
  }
  std::string output;
  output.resize(deflateBound(&zs, static_cast<uLong>(input.size())) + 64);
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  zs.avail_in = static_cast<uInt>(input.size());
  std::size_t total_out = 0;
  int ret = Z_OK;
  while (ret == Z_OK) {
    if (total_out >= output.size()) {
      output.resize(output.size() * 2 + 1024);
    }
    zs.next_out = reinterpret_cast<Bytef*>(output.data() + total_out);
    zs.avail_out = static_cast<uInt>(std::min<std::size_t>(output.size() - total_out, 1ULL << 28));
    ret = deflate(&zs, Z_FINISH);
    total_out = zs.total_out;
  }
  deflateEnd(&zs);
  if (ret != Z_STREAM_END) {
    throw std::runtime_error("cap_v2::CapLibraryIO: gzip compression failed");
  }
  output.resize(total_out);
  return output;
}

std::string gzipDecompress(const std::string& input)
{
  z_stream zs{};
  if (inflateInit2(&zs, 15 + 16) != Z_OK) {
    throw std::runtime_error("cap_v2::CapLibraryIO: inflateInit2 failed");
  }
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  zs.avail_in = static_cast<uInt>(input.size());
  std::string output;
  std::array<char, 65536> buf{};
  int ret = Z_OK;
  while (ret == Z_OK) {
    zs.next_out = reinterpret_cast<Bytef*>(buf.data());
    zs.avail_out = static_cast<uInt>(buf.size());
    ret = inflate(&zs, Z_NO_FLUSH);
    if (ret != Z_OK && ret != Z_STREAM_END) {
      inflateEnd(&zs);
      throw std::runtime_error("cap_v2::CapLibraryIO: gzip decompression failed");
    }
    const std::size_t produced = buf.size() - zs.avail_out;
    if (output.size() + produced > kMaxSerializedBytes) {
      inflateEnd(&zs);
      throw std::runtime_error("cap_v2::CapLibraryIO: decompressed library exceeds size limit");
    }
    output.append(buf.data(), produced);
  }
  inflateEnd(&zs);
  return output;
}

bool hasGzipMagic(const std::string& bytes)
{
  return bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0x1fu &&
         static_cast<unsigned char>(bytes[1]) == 0x8bu;
}

std::string serializeToBytes(const CapLibrary& lib)
{
  lib.validate();
  ByteWriter w;
  w.writeBytes(kLibraryMagic.data(), kLibraryMagic.size());
  w.writeU16(lib.header.major_version);
  w.writeU16(lib.header.minor_version);
  w.writeU32(lib.header.capability_flags);
  w.writeU8(lib.header.max_lateral_rank);
  w.writeU8(0);  // reserved
  w.writeU16(0); // reserved
  w.writeF64(lib.header.lateral_window_um);
  w.writeF64(lib.header.half_node_scale);
  w.writeF64(lib.header.background_er);
  w.writeString(lib.header.process_fingerprint);
  w.writeString(lib.header.process_model_version);
  w.writeString(lib.header.sampling_spec_version);
  w.writeString(lib.header.solver_info);

  // Layers
  w.writeU32(static_cast<std::uint32_t>(lib.layers.size()));
  for (const auto& l : lib.layers) {
    w.writeString(l.name);
    w.writeF64(l.wmin_um);
    w.writeF64(l.smin_um);
    w.writeF64(l.nominal_width_um);
    w.writeF64(l.z0_um);
    w.writeF64(l.z1_um);
    w.writeF64(l.side_tangent);
  }

  // Context area coefficients
  w.writeU32(static_cast<std::uint32_t>(lib.area_coeffs.size()));
  for (const auto& ac : lib.area_coeffs) {
    w.writeContext(ac.context);
    w.writeF64(ac.area_ref_ff_per_um2);
    w.writeF64(ac.area_below_ff_per_um2);
    w.writeF64(ac.area_above_ff_per_um2);
  }

  // Axis directory
  w.writeU32(static_cast<std::uint32_t>(lib.axes.size()));
  for (const auto& ax : lib.axes) {
    w.writeU8(static_cast<std::uint8_t>(ax.transform));
    w.writeU8(static_cast<std::uint8_t>(ax.interp));
    w.writeU16(0);
    w.writeF64(ax.scale);
    w.writeU32(static_cast<std::uint32_t>(ax.knots.size()));
    for (double k : ax.knots) {
      w.writeF64(k);
    }
  }

  // Tensor directory + payloads
  w.writeU32(static_cast<std::uint32_t>(lib.tensors.size()));
  for (const auto& t : lib.tensors) {
    w.writeU16(static_cast<std::uint16_t>(t.kind));
    w.writeContext(t.context);
    w.writeU8(static_cast<std::uint8_t>(t.axis_ids.size()));
    w.writeU8(static_cast<std::uint8_t>(t.channel_transforms.size()));
    for (std::uint32_t aid : t.axis_ids) {
      w.writeU32(aid);
    }
    for (ValueTransform tr : t.channel_transforms) {
      w.writeU8(static_cast<std::uint8_t>(tr));
    }
    w.writeU64(static_cast<std::uint64_t>(t.payload.size()));
    for (float v : t.payload) {
      w.writeF32(v);
    }
  }

  // Integrity footer: CRC32 over all preceding bytes.
  const std::uint32_t crc = computeCrc32(w.buffer().data(), w.buffer().size());
  w.writeU32(crc);
  return std::move(w.buffer());
}

CapLibrary deserializeFromBytes(const std::string& raw_bytes)
{
  if (raw_bytes.size() < kLibraryMagic.size() + 4) {
    throw std::runtime_error("cap_v2::CapLibraryIO: truncated V2 library");
  }
  const std::size_t body_size = raw_bytes.size() - 4;
  ByteReader footer_reader(raw_bytes.data() + body_size, 4);
  const std::uint32_t stored_crc = footer_reader.readU32();
  const std::uint32_t actual_crc = computeCrc32(raw_bytes.data(), body_size);
  if (stored_crc != actual_crc) {
    throw std::runtime_error("cap_v2::CapLibraryIO: CRC32 integrity check failed");
  }

  ByteReader r(raw_bytes.data(), body_size);
  std::array<char, 16> magic{};
  r.readBytes(magic.data(), magic.size());
  if (magic != kLibraryMagic) {
    throw std::runtime_error("cap_v2::CapLibraryIO: invalid V2 magic header");
  }

  CapLibrary lib;
  lib.header.major_version = r.readU16();
  lib.header.minor_version = r.readU16();
  if (lib.header.major_version != kFormatMajor) {
    throw std::runtime_error("cap_v2::CapLibraryIO: unsupported V2 major version");
  }
  lib.header.capability_flags = r.readU32();
  lib.header.max_lateral_rank = r.readU8();
  (void)r.readU8();
  (void)r.readU16();
  lib.header.lateral_window_um = r.readF64();
  lib.header.half_node_scale = r.readF64();
  lib.header.background_er = r.readF64();
  lib.header.process_fingerprint = r.readString();
  lib.header.process_model_version = r.readString();
  lib.header.sampling_spec_version = r.readString();
  lib.header.solver_info = r.readString();

  const std::uint32_t n_layers = r.readU32();
  if (n_layers == 0 || n_layers > 256) {
    throw std::runtime_error("cap_v2::CapLibraryIO: invalid layer count");
  }
  lib.layers.resize(n_layers);
  for (auto& l : lib.layers) {
    l.name = r.readString();
    l.wmin_um = r.readF64();
    l.smin_um = r.readF64();
    l.nominal_width_um = r.readF64();
    l.z0_um = r.readF64();
    l.z1_um = r.readF64();
    l.side_tangent = r.readF64();
  }

  const std::uint32_t n_areas = r.readU32();
  if (n_areas > kMaxRecordCount) {
    throw std::runtime_error("cap_v2::CapLibraryIO: invalid area coefficient count");
  }
  lib.area_coeffs.resize(n_areas);
  for (auto& ac : lib.area_coeffs) {
    ac.context = r.readContext();
    ac.area_ref_ff_per_um2 = r.readF64();
    ac.area_below_ff_per_um2 = r.readF64();
    ac.area_above_ff_per_um2 = r.readF64();
  }

  const std::uint32_t n_axes = r.readU32();
  if (n_axes > kMaxRecordCount) {
    throw std::runtime_error("cap_v2::CapLibraryIO: invalid axis count");
  }
  lib.axes.resize(n_axes);
  for (auto& ax : lib.axes) {
    const std::uint8_t tr = r.readU8();
    const std::uint8_t ip = r.readU8();
    (void)r.readU16();
    if (tr > static_cast<std::uint8_t>(AxisTransform::kPiecewiseOffset) ||
        ip > static_cast<std::uint8_t>(AxisInterp::kPchip)) {
      throw std::runtime_error("cap_v2::CapLibraryIO: unknown axis transform or interp code");
    }
    ax.transform = static_cast<AxisTransform>(tr);
    ax.interp = static_cast<AxisInterp>(ip);
    ax.scale = r.readF64();
    const std::uint32_t n_knots = r.readU32();
    if (n_knots == 0 || n_knots > 65536u) {
      throw std::runtime_error("cap_v2::CapLibraryIO: invalid axis knot count");
    }
    ax.knots.resize(n_knots);
    for (double& k : ax.knots) {
      k = r.readF64();
    }
  }

  const std::uint32_t n_tensors = r.readU32();
  if (n_tensors > kMaxRecordCount) {
    throw std::runtime_error("cap_v2::CapLibraryIO: invalid tensor count");
  }
  lib.tensors.resize(n_tensors);
  for (auto& t : lib.tensors) {
    const std::uint16_t kind_raw = r.readU16();
    if (kind_raw > static_cast<std::uint16_t>(ResponseKind::kLateralRankIncrement)) {
      throw std::runtime_error("cap_v2::CapLibraryIO: unknown tensor response kind");
    }
    t.kind = static_cast<ResponseKind>(kind_raw);
    t.context = r.readContext();
    const std::uint8_t nd = r.readU8();
    const std::uint8_t nc = r.readU8();
    if (nd == 0 || nd > kMaxTensorDims || nc == 0 || nc > kMaxTensorChannels) {
      throw std::runtime_error("cap_v2::CapLibraryIO: invalid tensor rank or channels");
    }
    t.axis_ids.resize(nd);
    for (std::uint32_t& aid : t.axis_ids) {
      aid = r.readU32();
    }
    t.channel_transforms.resize(nc);
    for (ValueTransform& tr : t.channel_transforms) {
      const std::uint8_t raw_tr = r.readU8();
      if (raw_tr > static_cast<std::uint8_t>(ValueTransform::kLogGeomNormalized)) {
        throw std::runtime_error("cap_v2::CapLibraryIO: unknown channel value transform");
      }
      tr = static_cast<ValueTransform>(raw_tr);
    }
    const std::uint64_t n_vals = r.readU64();
    if (n_vals > kMaxSerializedBytes / sizeof(float) || n_vals * sizeof(float) > r.remaining()) {
      throw std::runtime_error("cap_v2::CapLibraryIO: truncated tensor payload");
    }
    t.payload.resize(static_cast<std::size_t>(n_vals));
    for (float& v : t.payload) {
      v = r.readF32();
    }
  }

  if (r.remaining() != 0) {
    throw std::runtime_error("cap_v2::CapLibraryIO: unexpected trailing bytes in V2 library");
  }
  lib.validate();
  lib.buildIndices();
  return lib;
}

}  // namespace

void serializeCapLibrary(const CapLibrary& lib, std::ostream& out)
{
  const std::string bytes = serializeToBytes(lib);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!out) {
    throw std::runtime_error("cap_v2::serializeCapLibrary: stream write error");
  }
}

CapLibrary deserializeCapLibrary(std::istream& in)
{
  std::ostringstream ss;
  ss << in.rdbuf();
  if (!in.eof() && in.fail()) {
    throw std::runtime_error("cap_v2::deserializeCapLibrary: stream read error");
  }
  std::string bytes = ss.str();
  if (bytes.size() > kMaxSerializedBytes) {
    throw std::runtime_error("cap_v2::deserializeCapLibrary: input exceeds size limit");
  }
  if (hasGzipMagic(bytes)) {
    bytes = gzipDecompress(bytes);
  }
  return deserializeFromBytes(bytes);
}

void writeCapLibraryFile(const std::string& path, const CapLibrary& lib, bool compress)
{
  std::string payload = serializeToBytes(lib);
  if (compress) {
    payload = gzipCompress(payload);
  }
  const std::filesystem::path target(path);
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path());
  }
  static std::atomic<std::uint64_t> counter{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path tmp =
      target.parent_path() /
      (target.filename().string() + ".tmp." + std::to_string(stamp) + "." + std::to_string(counter.fetch_add(1)));
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      throw std::runtime_error("cap_v2::writeCapLibraryFile: cannot open temp file: " + tmp.string());
    }
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    out.flush();
    out.close();
    if (!out) {
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      throw std::runtime_error("cap_v2::writeCapLibraryFile: write/flush/close failed: " + tmp.string());
    }
  }
  std::error_code ec;
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    throw std::runtime_error("cap_v2::writeCapLibraryFile: atomic rename failed: " + target.string());
  }
}

CapLibrary readCapLibraryFile(const std::string& path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("cap_v2::readCapLibraryFile: cannot open file: " + path);
  }
  return deserializeCapLibrary(in);
}

bool isCapLibraryV2File(const std::string& path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::array<char, 16> head{};
  in.read(head.data(), static_cast<std::streamsize>(head.size()));
  const std::size_t n = static_cast<std::size_t>(in.gcount());
  if (n >= kLibraryMagic.size() && head == kLibraryMagic) {
    return true;
  }
  if (n >= 2 && static_cast<unsigned char>(head[0]) == 0x1fu && static_cast<unsigned char>(head[1]) == 0x8bu) {
    // Peek first 16 decompressed bytes via zlib (4 KiB buffer handles long gzip FNAME/FCOMMENT/FEXTRA headers).
    in.clear();
    in.seekg(0);
    std::array<char, 4096> comp{};
    in.read(comp.data(), static_cast<std::streamsize>(comp.size()));
    const std::size_t cn = static_cast<std::size_t>(in.gcount());
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 16) != Z_OK) return false;
    zs.next_in = reinterpret_cast<Bytef*>(comp.data());
    zs.avail_in = static_cast<uInt>(cn);
    std::array<char, 16> plain{};
    zs.next_out = reinterpret_cast<Bytef*>(plain.data());
    zs.avail_out = static_cast<uInt>(plain.size());
    const int ret = inflate(&zs, Z_NO_FLUSH);
    const std::size_t out_n = plain.size() - zs.avail_out;
    inflateEnd(&zs);
    return (ret == Z_OK || ret == Z_STREAM_END) && out_n == kLibraryMagic.size() && plain == kLibraryMagic;
  }
  return false;
}

}  // namespace ircx::cap_v2
