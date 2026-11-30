// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/ContainerDetail.h"
#include "binary/v3/BinaryV3Writer.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

#include <zlib.h>
#ifdef ECCDB_V3_HAVE_ZSTD
#include <zstd.h>
#endif

#if __has_include(<xxhash.h>)
#include <xxhash.h>
#else
// Public libxxhash 0.8 XXH3 streaming ABI for hosts that ship the runtime
// library separately from the development headers.
extern "C" {
struct XXH128_hash_t { uint64_t low64, high64; };
XXH3_state_s* XXH3_createState();
int XXH3_freeState(XXH3_state_s*);
int XXH3_128bits_reset(XXH3_state_s*);
int XXH3_128bits_update(XXH3_state_s*, const void*, std::size_t);
XXH128_hash_t XXH3_128bits_digest(const XXH3_state_s*);
}
#endif

namespace eccdb::binary_v3 {

BinaryCodec BinaryV3Writer::availableCodec(BinaryCodec requested)
{
#ifndef ECCDB_V3_HAVE_ZSTD
  if (requested == BinaryCodec::kZstd) return BinaryCodec::kZlib;
#endif
  return requested;
}

namespace detail {

Fingerprint::Fingerprint() : _state(XXH3_createState(), freeState)
{
  if (!_state || XXH3_128bits_reset(_state.get()) != 0) throw std::runtime_error("Binary v3 fingerprint initialization failed");
}

void Fingerprint::freeState(XXH3_state_s* state)
{
  XXH3_freeState(state);
}

ContentHash Fingerprint::digest() const
{
  const auto hash = XXH3_128bits_digest(_state.get());
  return {hash.low64, hash.high64};
}

void Fingerprint::update(std::span<const char> data)
{
  if (!data.empty() && XXH3_128bits_update(_state.get(), data.data(), data.size()) != 0) {
    throw std::runtime_error("Binary v3 fingerprint update failed");
  }
}

uint32_t crc(std::span<const char> data)
{
  return crc32_z(0, reinterpret_cast<const Bytef*>(data.data()), data.size());
}

bool known(uint32_t type) noexcept
{
  return (type >= 1 && type <= 0x000f) || (type >= 0x1001 && type <= 0x1006);
}

std::vector<char> compress(BinaryCodec codec, std::span<const char> raw)
{
#ifdef ECCDB_V3_HAVE_ZSTD
  if (codec == BinaryCodec::kZstd) {
    std::vector<char> stored(ZSTD_compressBound(raw.size()));
    const auto length = ZSTD_compress(stored.data(), stored.size(), raw.data(), raw.size(), 3);
    if (ZSTD_isError(length)) throw std::runtime_error(ZSTD_getErrorName(length));
    stored.resize(length);
    return stored;
  }
#endif
  if (codec != BinaryCodec::kZlib || raw.size() > std::numeric_limits<uLong>::max()) {
    throw std::runtime_error("invalid Binary v3 codec or zlib input size");
  }
  uLongf length = compressBound(raw.size());
  std::vector<char> stored(length);
  if (compress2(reinterpret_cast<Bytef*>(stored.data()), &length, reinterpret_cast<const Bytef*>(raw.data()),
                raw.size(), Z_BEST_SPEED) != Z_OK) {
    throw std::runtime_error("Binary v3 zlib compression failed");
  }
  stored.resize(length);
  return stored;
}

std::vector<char> decompress(const BinaryV3ChunkEntry& entry, std::vector<char> data)
{
  const auto codec = static_cast<BinaryCodec>(entry.codec);
  if (codec == BinaryCodec::kNone) return data;
#ifdef ECCDB_V3_HAVE_ZSTD
  if (codec == BinaryCodec::kZstd) {
    const auto frame_size = ZSTD_findFrameCompressedSize(data.data(), data.size());
    if (frame_size != data.size() || ZSTD_getFrameContentSize(data.data(), data.size()) != entry.raw_bytes) {
      throw std::runtime_error("invalid Binary v3 zstd frame");
    }
    std::vector<char> raw(entry.raw_bytes);
    const auto length = ZSTD_decompress(raw.data(), raw.size(), data.data(), data.size());
    if (length != raw.size()) throw std::runtime_error("Binary v3 zstd decompression failed");
    return raw;
  }
#endif
  if (codec != BinaryCodec::kZlib) throw std::runtime_error("unsupported Binary v3 chunk codec");
  z_stream stream{};
  if (inflateInit(&stream) != Z_OK) {
    throw std::runtime_error("Binary v3 zlib initialization failed");
  }
  struct InflateScope
  {
    z_stream& stream;
    ~InflateScope() { inflateEnd(&stream); }
  } scope{stream};

  std::vector<char> raw;
  std::array<char, 64 * 1024> block;
  std::size_t consumed = 0;
  int result;
  do {
    if (stream.avail_in == 0 && consumed < data.size()) {
      stream.avail_in = std::min<std::size_t>(data.size() - consumed, std::numeric_limits<uInt>::max());
      stream.next_in = reinterpret_cast<Bytef*>(data.data() + consumed);
      consumed += stream.avail_in;
    }
    stream.next_out = reinterpret_cast<Bytef*>(block.data());
    stream.avail_out = block.size();
    result = inflate(&stream, Z_NO_FLUSH);
    const auto length = block.size() - stream.avail_out;
    if ((result != Z_OK && result != Z_STREAM_END) || length > entry.raw_bytes - raw.size()) {
      throw std::runtime_error("Binary v3 zlib decompression failed");
    }
    raw.insert(raw.end(), block.data(), block.data() + length);
  } while (result != Z_STREAM_END);
  if (raw.size() != entry.raw_bytes || consumed - stream.avail_in != data.size()) {
    throw std::runtime_error("Binary v3 zlib size mismatch");
  }
  return raw;
}

}  // namespace detail
}  // namespace eccdb::binary_v3
