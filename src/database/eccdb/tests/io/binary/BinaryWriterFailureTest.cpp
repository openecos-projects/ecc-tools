#include <gtest/gtest.h>
#include <zlib.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <iterator>
#include <stdexcept>
#include <thread>

#include "RoutedDefFixture.h"
#include "binary/v3/BinaryV3Writer.h"
#include "binary/v3/ContainerDetail.h"

namespace {

enum class Failure { kNone, kCreate, kReset, kUpdate };
thread_local Failure pending_failure = Failure::kNone;
std::atomic<bool> fail_compression{false};
const auto main_thread = std::this_thread::get_id();

bool takeFailure(Failure stage)
{
  if (pending_failure != stage) return false;
  pending_failure = Failure::kNone;
  return true;
}

}

extern "C" {
XXH3_state_s* __real_XXH3_createState();
int __real_XXH3_128bits_reset(XXH3_state_s*);
int __real_XXH3_128bits_update(XXH3_state_s*, const void*, std::size_t);
int __real_compress2(Bytef*, uLongf*, const Bytef*, uLong, int);

XXH3_state_s* __wrap_XXH3_createState()
{
  return takeFailure(Failure::kCreate) ? nullptr : __real_XXH3_createState();
}

int __wrap_XXH3_128bits_reset(XXH3_state_s* state)
{
  return takeFailure(Failure::kReset) ? 1 : __real_XXH3_128bits_reset(state);
}

int __wrap_XXH3_128bits_update(XXH3_state_s* state, const void* bytes, std::size_t length)
{
  return takeFailure(Failure::kUpdate) ? 1 : __real_XXH3_128bits_update(state, bytes, length);
}

int __wrap_compress2(Bytef* output, uLongf* size, const Bytef* input, uLong length, int level)
{
  if (std::this_thread::get_id() != main_thread && fail_compression.exchange(false)) return Z_MEM_ERROR;
  return __real_compress2(output, size, input, length, level);
}
}

namespace eccdb::binary_v3 {
namespace {

TEST(BinaryWriterFailureTest, FingerprintReportsInitializationErrorsAndRetriesCleanly)
{
  for (const auto stage : {Failure::kCreate, Failure::kReset}) {
    pending_failure = stage;
    EXPECT_THROW((void) detail::Fingerprint{}, std::runtime_error);
    EXPECT_EQ(pending_failure, Failure::kNone);
    EXPECT_NO_THROW((void) detail::Fingerprint{});
  }
}

TEST(BinaryWriterFailureTest, EmptyFingerprintUpdateSkipsTheBackendAndFailedUpdateCanBeRetried)
{
  const std::array input{'L', 'E', 'F'};
  detail::Fingerprint expected;
  expected.update(input);
  detail::Fingerprint actual;
  pending_failure = Failure::kUpdate;
  EXPECT_NO_THROW(actual.update({}));
  EXPECT_EQ(pending_failure, Failure::kUpdate);
  EXPECT_THROW(actual.update(input), std::runtime_error);
  actual.update(input);
  EXPECT_EQ(actual.digest().low64, expected.digest().low64);
  EXPECT_EQ(actual.digest().high64, expected.digest().high64);
}

TEST(BinaryWriterFailureTest, WorkerCompressionFailurePreservesArchiveAndAllowsRetry)
{
  test::TemporaryDirectory files;
  const auto destination = files.write("design.edb", "previous");
  const std::array<BinaryV3Chunk, 2> chunks{{
      {{.chunk_type = static_cast<uint32_t>(BinaryV3ChunkType::kSymbolTable)}, std::vector<char>(65536, 'a')},
      {{.chunk_type = static_cast<uint32_t>(BinaryV3ChunkType::kTechLayersPod)}, std::vector<char>(65536, 'b')},
  }};
  const auto write = [&] { BinaryV3Writer::write(destination, BinaryDomainKind::kTech, chunks, {BinaryCodec::kZlib, 2}); };
  fail_compression = true;
  try {
    write();
    ADD_FAILURE() << "Expected worker compression failure";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "Binary v3 zlib compression failed");
  }
  EXPECT_FALSE(fail_compression.exchange(false));
  EXPECT_EQ(test::read(destination), "previous");
  namespace fs = std::filesystem;
  EXPECT_EQ(std::distance(fs::directory_iterator(destination.parent_path()), fs::directory_iterator()), 1);
  write();
  const auto reference = files.path("serial.edb");
  BinaryV3Writer::write(reference, BinaryDomainKind::kTech, chunks, {BinaryCodec::kZlib, 1});
  EXPECT_EQ(test::read(destination), test::read(reference));
}

}
}
