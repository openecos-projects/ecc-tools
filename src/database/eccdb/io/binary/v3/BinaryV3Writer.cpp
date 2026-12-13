// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/BinaryV3Writer.h"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "binary/v3/ContainerDetail.h"
#include "design/schema/DesignEntitySchema.h"

namespace eccdb::binary_v3 {
namespace {

void writeBytes(std::ostream& output, std::span<const char> bytes)
{
  if (!bytes.empty()) output.write(bytes.data(), bytes.size());
  if (!output) throw std::runtime_error("failed to write Binary v3 archive");
}

std::size_t compressionWorkerCount(std::span<const BinaryV3Chunk> chunks, BinaryCodec codec, uint32_t thread_limit)
{
  if (codec == BinaryCodec::kNone || chunks.size() < 2 || thread_limit == 1) return 1;
  constexpr std::size_t min_parallel_bytes = 64 * 1024;
  std::size_t remaining = min_parallel_bytes;
  for (const auto& chunk : chunks) {
    remaining -= std::min(remaining, chunk.bytes.size());
    if (remaining == 0) break;
  }
  if (remaining != 0) return 1;

  if (thread_limit == 0) thread_limit = std::min(std::thread::hardware_concurrency(), 8u);
  return std::min<std::size_t>(chunks.size(), thread_limit);
}

template <typename WriteChunk>
bool writeInParallel(std::span<const BinaryV3Chunk> chunks, BinaryCodec codec, std::size_t count, const WriteChunk& write_chunk)
{
  std::vector<std::optional<std::vector<char>>> slots(count);
  std::mutex mutex;
  std::condition_variable_any changed;
  std::exception_ptr error;
  std::size_t next = 0;
  std::size_t written = 0;

  const auto compress_chunks = [&](std::stop_token stop) {
    try {
      for (;;) {
        std::unique_lock lock(mutex);
        changed.wait(lock, stop, [&] { return error || next == chunks.size() || next - written < count; });
        if (stop.stop_requested() || error || next == chunks.size()) {
          return;
        }
        const auto index = next++;
        lock.unlock();
        auto bytes = detail::compress(codec, chunks[index].bytes);
        if (bytes.capacity() - bytes.size() > std::max<std::size_t>(64 * 1024, bytes.size() / 4)) {
          bytes.shrink_to_fit();
        }
        lock.lock();
        slots[index % count].emplace(std::move(bytes));
        changed.notify_all();
      }
    } catch (...) {
      const std::lock_guard lock(mutex);
      if (!error) error = std::current_exception();
      changed.notify_all();
    }
  };

  // Stop-aware waits let jthread destruction wake and join the workers during unwinding.
  std::vector<std::jthread> workers;
  workers.reserve(count);
  // Keep workers from claiming chunks until startup succeeds.
  std::unique_lock startup_lock(mutex);
  try {
    for (std::size_t worker = 0; worker < count; ++worker) {
      workers.emplace_back(compress_chunks);
    }
  } catch (const std::system_error&) {
    for (auto& worker : workers) {
      worker.request_stop();
    }
    startup_lock.unlock();
    workers.clear();
    return false;
  }
  startup_lock.unlock();

  for (std::size_t index = 0; index < chunks.size(); ++index) {
    auto& slot = slots[index % count];
    {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return error || slot.has_value(); });
      if (error) std::rethrow_exception(error);
    }
    // The slot stays reserved through the write. Release its buffer before workers can reuse it.
    write_chunk(chunks[index], *slot);
    {
      const std::lock_guard lock(mutex);
      slot.reset();
      ++written;
    }
    changed.notify_all();
  }
  return true;
}

class PendingFile
{
 public:
  explicit PendingFile(const std::filesystem::path& destination)
  {
    static std::atomic<uint64_t> serial{};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    do {
      _directory = destination;
      _directory += ".partial-" + std::to_string(now) + '-' + std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
    } while (!std::filesystem::create_directory(_directory));
  }

  ~PendingFile()
  {
    std::error_code ignored;
    std::filesystem::remove_all(_directory, ignored);
  }

  [[nodiscard]] std::filesystem::path path() const { return _directory / "archive"; }

 private:
  std::filesystem::path _directory;
};

}  // namespace

BinaryV3FileHeader BinaryV3Writer::write(const std::filesystem::path& path, BinaryDomainKind domain,
                                       std::span<const BinaryV3Chunk> chunks, BinaryWriteOptions options,
                                       uint64_t tech_hash, uint64_t lib_hash)
{
  if (chunks.size() > UINT32_MAX) throw std::length_error("too many Binary v3 chunks");
  const auto codec = availableCodec(options.codec);
  if (codec > BinaryCodec::kZlib || domain < BinaryDomainKind::kTech || domain > BinaryDomainKind::kBundle) {
    throw std::invalid_argument("invalid Binary v3 domain or codec");
  }
  std::set<uint32_t> seen;
  for (const auto& chunk : chunks) {
    if (!seen.insert(chunk.entry.chunk_type).second) throw std::invalid_argument("duplicate Binary v3 chunk");
  }

  BinaryV3FileHeader header{};
  std::memcpy(header.magic, kMagic, sizeof(kMagic));
  header.format_major = 3;
  header.domain_kind = static_cast<uint16_t>(domain);
  if constexpr (sizeof(DesignEntity) == 8) header.flags |= kEntity64;
  if (domain == BinaryDomainKind::kBundle || domain == BinaryDomainKind::kDesign) {
    header.flags |= kNativeDesignOnly;
  } else if (codec == BinaryCodec::kNone) {
    header.flags |= kViewerMmap;
  }
  header.dep_tech_hash = tech_hash;
  header.dep_lib_hash = lib_hash;
  header.chunk_count = static_cast<uint32_t>(chunks.size());

  PendingFile pending(path);
  std::ofstream output(pending.path(), std::ios::binary | std::ios::trunc);
  writeBytes(output, detail::bytes(header));
  std::vector<BinaryV3ChunkEntry> entries;
  entries.reserve(chunks.size());
  uint64_t offset = sizeof(header);
  const char padding[8]{};
  const auto write_chunk = [&](const BinaryV3Chunk& chunk, std::span<const char> stored) {
    auto entry = chunk.entry;
    entry.codec = static_cast<uint8_t>(codec);
    entry.crc32 = 0;
    entry.file_offset = offset;
    entry.stored_bytes = stored.size();
    entry.raw_bytes = chunk.bytes.size();
    writeBytes(output, stored);
    offset += stored.size();
    writeBytes(output, std::span{padding, detail::align8(offset) - offset});
    offset = detail::align8(offset);
    entries.push_back(entry);
  };
  const auto workers = compressionWorkerCount(chunks, codec, options.compression_threads);
  if (workers <= 1 || !writeInParallel(chunks, codec, workers, write_chunk)) {
    for (const auto& chunk : chunks) {
      if (codec == BinaryCodec::kNone) {
        write_chunk(chunk, chunk.bytes);
      } else {
        write_chunk(chunk, detail::compress(codec, chunk.bytes));
      }
    }
  }
  header.toc_offset = offset;
  // ECC parallel STA inspects the fixed header before dispatching a bundle.
  // Its TOC reader requires this field, but never needs a payload scan.
  if (domain == BinaryDomainKind::kBundle) {
    header.header_crc32 = crc32(0, reinterpret_cast<const Bytef*>(&header), offsetof(BinaryV3FileHeader, header_crc32));
  }
  const auto toc = detail::bytes(std::span<const BinaryV3ChunkEntry>{entries});
  writeBytes(output, toc);
  output.seekp(0);
  writeBytes(output, detail::bytes(header));
  output.close();
  if (!output) throw std::runtime_error("failed to close Binary v3 archive");
  std::filesystem::rename(pending.path(), path);
  return header;
}

}  // namespace eccdb::binary_v3
