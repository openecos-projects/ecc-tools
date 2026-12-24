// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#ifdef __linux__
#include <endian.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <sys/xattr.h>
#endif

#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "ComplexDefFixture.h"
#include "RoutedDefFixture.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "detail/GzipStreamBuf.h"

namespace eccdb {
namespace {

namespace fs = std::filesystem;

class ScopedUmask
{
 public:
  explicit ScopedUmask(mode_t mask) : _previous(::umask(mask)) {}
  ~ScopedUmask() { ::umask(_previous); }
  ScopedUmask(const ScopedUmask&) = delete;
  ScopedUmask& operator=(const ScopedUmask&) = delete;

 private:
  mode_t _previous;
};

#ifdef __linux__
constexpr char kAccessAcl[] = "system.posix_acl_access";
constexpr char kDefaultAcl[] = "system.posix_acl_default";

struct TestAcl
{
  posix_acl_xattr_header header{htole32(POSIX_ACL_XATTR_VERSION)};
  std::array<posix_acl_xattr_entry, 5> entries;
};

TestAcl readOnlyNamedUserAcl()
{
  const auto named_user = ::getuid() == 0 ? 1u : 0u;
  const auto undefined = htole32(static_cast<unsigned>(ACL_UNDEFINED_ID));
  return {.entries = {{{htole16(ACL_USER_OBJ), htole16(ACL_READ | ACL_WRITE), undefined},
                       {htole16(ACL_USER), htole16(ACL_READ), htole32(named_user)},
                       {htole16(ACL_GROUP_OBJ), htole16(0), undefined},
                       {htole16(ACL_MASK), htole16(ACL_READ), undefined},
                       {htole16(ACL_OTHER), htole16(0), undefined}}}};
}
#endif

class DefGzipRoundTripTest : public test::ComplexDefFixture
{
 protected:
  void SetUp() override
  {
    ComplexDefFixture::SetUp();
    DefDesignImporter(design).import(temporary.write("complex.def", test::kComplexDef));
  }

  test::TemporaryDirectory temporary;
  DesignStore design{tech, library.libraryRegistry()};
  const DefDesignExporter exporter{design};
};

TEST_F(DefGzipRoundTripTest, ReopensGzipExportsWithEitherExtensionCase)
{
  const auto text = exporter.exportText();

  for (const auto* filename : {"out.def.gz", "out.def.GZ"}) {
    SCOPED_TRACE(filename);
    const auto compressed = temporary.path(filename);
    exporter.write(compressed);
    std::unique_ptr<gzFile_s, decltype(&gzclose)> gzip(gzopen(compressed.c_str(), "rb"), gzclose);
    ASSERT_TRUE(gzip);
    EXPECT_EQ(gzdirect(gzip.get()), 0);

    DesignStore reopened{tech, library.libraryRegistry()};
    DefDesignImporter(reopened).import(compressed);
    test::expectComplexRouting(reopened);
    EXPECT_EQ(DefDesignExporter(reopened).exportText(), text);
  }

  const auto truncated = temporary.path("out.def.gz");
  std::filesystem::resize_file(truncated, std::filesystem::file_size(truncated) - 1);
  DesignStore incomplete{tech, library.libraryRegistry()};
  EXPECT_THROW(DefDesignImporter(incomplete).import(truncated), std::runtime_error);
  EXPECT_FALSE(incomplete.globalStorage().hasDieArea());
}

TEST_F(DefGzipRoundTripTest, SelectsCompressionOnlyByTheCompleteFinalExtension)
{
  const auto expected = exporter.exportText();
  for (const auto* filename : {"mixed.def.Gz", "mixed.def.gZ", "plain.def.gx", "plain.def.Gx", "plain.def.xZ", "plain.gz.def"}) {
    SCOPED_TRACE(filename);
    const auto path = temporary.path(filename);
    exporter.write(path);
    const auto bytes = test::read(path);
    if (std::string_view{filename}.starts_with("mixed")) {
      EXPECT_TRUE(bytes.starts_with("\x1f\x8b"));
    } else {
      EXPECT_EQ(bytes, expected);
    }
    DesignStore restored{tech, library.libraryRegistry()};
    DefDesignImporter(restored).import(path);
    EXPECT_EQ(DefDesignExporter(restored).exportText(), expected);
  }
}

TEST_F(DefGzipRoundTripTest, RejectsMissingInputsDirectoriesAndCyclicLinks)
{
  DesignStore restored{tech, library.libraryRegistry()};
  for (const auto* filename : {"missing.def", "missing.def.gz"}) {
    const auto missing = temporary.path(filename);
    EXPECT_THROW(DefDesignImporter(restored).import(missing), std::runtime_error);
    EXPECT_FALSE(restored.globalStorage().hasInfo());
    EXPECT_FALSE(fs::exists(missing));
  }
  const auto directory = temporary.path("directory.def.gz");
  ASSERT_TRUE(fs::create_directory(directory));
  EXPECT_THROW(exporter.write(directory), std::runtime_error);
  EXPECT_TRUE(fs::is_empty(directory));
  const auto first = temporary.path("first.def.gz");
  const auto second = temporary.path("second.def.gz");
  fs::create_symlink(second.filename(), first);
  fs::create_symlink(first.filename(), second);
  EXPECT_THROW(exporter.write(first), fs::filesystem_error);
  EXPECT_EQ(fs::read_symlink(first), second.filename());
  EXPECT_EQ(fs::read_symlink(second), first.filename());
  EXPECT_EQ(std::distance(fs::directory_iterator(temporary.path(".")), fs::directory_iterator()), 4);
}

TEST_F(DefGzipRoundTripTest, RollsBackParsedDesignOnDamagedTrailingGzipMemberAndResetsPlainReader)
{
  const auto path = temporary.path("members.def.gz");
  exporter.write(path);
  const std::string padding(128 * 1024, ' ');
  std::unique_ptr<gzFile_s, decltype(&gzclose)> member(gzopen(path.c_str(), "ab"), gzclose);
  ASSERT_TRUE(member);
  ASSERT_EQ(gzwrite(member.get(), padding.data(), padding.size()), padding.size());
  ASSERT_EQ(gzclose(member.release()), Z_OK);
  DesignStore intact{tech, library.libraryRegistry()};
  DefDesignImporter(intact).import(path);
  EXPECT_EQ(DefDesignExporter(intact).exportText(), exporter.exportText());
  auto corrupted = test::read(path);
  ASSERT_GE(corrupted.size(), 8u);
  corrupted[corrupted.size() - 8] ^= 1;
  const auto damaged = temporary.write("damaged.def.gz", corrupted);
  DesignStore recovered{tech, library.libraryRegistry()};
  try {
    DefDesignImporter(recovered).import(damaged);
    FAIL() << "Accepted a damaged gzip member after END DESIGN";
  } catch (const std::runtime_error& error) {
    EXPECT_TRUE(std::string_view{error.what()}.starts_with("cannot decompress DEF file")) << error.what();
  }
  EXPECT_FALSE(recovered.globalStorage().hasInfo());
  EXPECT_FALSE(recovered.globalStorage().hasDieArea());
  EXPECT_EQ(recovered.floorplanStorage().defExtensions(), nullptr);
  EXPECT_EQ(recovered.floorplanStorage().rowCount(), 0u);
  EXPECT_EQ(recovered.floorplanStorage().trackGridCount(), 0u);
  EXPECT_EQ(recovered.floorplanStorage().gcellGridCount(), 0u);
  EXPECT_EQ(recovered.netlistStorage().instanceCount(), 0u);
  EXPECT_EQ(recovered.netlistStorage().netCount(), 0u);
  EXPECT_EQ(recovered.routingStorage().viaCount(), 0u);
  EXPECT_EQ(recovered.routingStorage().wireCount(), 0u);
  EXPECT_EQ(recovered.constraintStorage().blockageCount(), 0u);
  DefDesignImporter(recovered).import(temporary.path("complex.def"));
  test::expectComplexRouting(recovered);
  EXPECT_EQ(DefDesignExporter(recovered).exportText(), exporter.exportText());
}

TEST(GzipOutputBufferTest, PreservesByteOrderAcrossOverflowDirectWritesAndFinish)
{
  test::TemporaryDirectory files;
  const auto path = files.path("bytes.gz");
  auto* file = io_detail::openGzip(path, "wb");
  ASSERT_NE(file, nullptr);
  io_detail::GzipOutputBuffer buffer(file);
  const std::string prefix(32767, 'a');
  const std::string block(32768, 'b');
  EXPECT_EQ(buffer.sputn(prefix.data(), 0), 0);
  EXPECT_EQ(buffer.sputn(prefix.data(), prefix.size()), prefix.size());
  EXPECT_EQ(buffer.sputc('x'), 'x');
  EXPECT_EQ(buffer.sputc('y'), 'y');
  EXPECT_EQ(buffer.sputn(prefix.data(), prefix.size()), prefix.size());
  EXPECT_EQ(buffer.sputn("ab", 2), 2);
  EXPECT_EQ(buffer.sputn(block.data(), block.size()), block.size());
  EXPECT_EQ(buffer.pubsync(), 0);
  EXPECT_EQ(buffer.sputc('z'), 'z');
  EXPECT_TRUE(buffer.finish());
  EXPECT_FALSE(buffer.finish());
  EXPECT_EQ(buffer.sputn("end", 3), 0);
  EXPECT_EQ(buffer.sputc('!'), std::char_traits<char>::eof());
  EXPECT_EQ(buffer.pubsync(), -1);
  const auto expected = prefix + "xy" + prefix + "ab" + block + 'z';
  std::unique_ptr<gzFile_s, decltype(&gzclose)> input(io_detail::openGzip(path, "rb"), gzclose);
  ASSERT_TRUE(input);
  std::string restored(expected.size() + 1, '\0');
  ASSERT_EQ(gzread(input.get(), restored.data(), restored.size()), expected.size());
  restored.resize(expected.size());
  EXPECT_EQ(restored, expected);
}

TEST(GzipOutputBufferTest, RetainsFlushFailureOnAReadOnlyHandle)
{
  test::TemporaryDirectory files;
  const auto path = files.write("read-only.gz", "original contents");
  const std::string block(32768, 'x');
  for (const auto size : {2u, 32768u}) {
    auto* file = io_detail::openGzip(path, "rb");
    ASSERT_NE(file, nullptr);
    io_detail::GzipOutputBuffer buffer(file);
    EXPECT_EQ(buffer.sputn(block.data(), block.size() - 1), block.size() - 1);
    EXPECT_EQ(buffer.sputn(block.data(), size), 0);
    EXPECT_EQ(buffer.pubsync(), -1);
    EXPECT_FALSE(buffer.finish());
  }
  EXPECT_EQ(test::read(path), "original contents");
}

TEST_F(DefGzipRoundTripTest, GzipExportFailurePreservesExistingOutput)
{
  const auto invalid = temporary.path("missing") / "out.def.gz";
  EXPECT_THROW(exporter.write(invalid), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(invalid.parent_path()));

  const auto compressed = temporary.path("out.def.gz");
  const DesignStore incomplete{tech, library.libraryRegistry()};
  EXPECT_THROW(DefDesignExporter(incomplete).write(compressed), std::logic_error);
  EXPECT_FALSE(std::filesystem::exists(compressed));

  exporter.write(compressed);
  const auto original = test::read(compressed);
  EXPECT_THROW(DefDesignExporter(incomplete).write(compressed), std::logic_error);
  EXPECT_EQ(test::read(compressed), original);
  EXPECT_EQ(std::distance(std::filesystem::directory_iterator(temporary.path(".")), std::filesystem::directory_iterator()), 2);

  if (std::filesystem::exists("/dev/full")) {
    const auto full = temporary.path("full.def.gz");
    std::filesystem::create_symlink("/dev/full", full);
    EXPECT_THROW(exporter.write(full), std::runtime_error);
    EXPECT_TRUE(std::filesystem::is_symlink(full));
  }
}

TEST_F(DefGzipRoundTripTest, GzipExportAtomicallyReplacesSymlinkTarget)
{
  const auto relative_target = std::filesystem::path("targets") / "out.def.gz";
  const auto target = temporary.path("targets/out.def.gz");
  std::filesystem::create_directory(target.parent_path());
  exporter.write(target);
  const auto original = test::read(target);
  const auto original_inode = temporary.path("targets/original.def.gz");
  std::filesystem::create_hard_link(target, original_inode);
  const auto link = temporary.path("link.def.gz");
  std::filesystem::create_symlink(relative_target, link);

  const DesignStore incomplete{tech, library.libraryRegistry()};
  EXPECT_THROW(DefDesignExporter(incomplete).write(link), std::logic_error);
  EXPECT_EQ(test::read(target), original);
  ASSERT_TRUE(std::filesystem::is_symlink(link));
  EXPECT_TRUE(std::filesystem::equivalent(target, original_inode));

  auto info = design.globalStorage().info();
  info.name = "replacement";
  design.globalStorage().setInfo(std::move(info));
  exporter.write(link);
  ASSERT_TRUE(std::filesystem::is_symlink(link));
  EXPECT_EQ(std::filesystem::read_symlink(link), relative_target);
  EXPECT_FALSE(std::filesystem::equivalent(target, original_inode));
  EXPECT_EQ(test::read(original_inode), original);

  DesignStore reopened{tech, library.libraryRegistry()};
  DefDesignImporter(reopened).import(link);
  EXPECT_EQ(DefDesignExporter(reopened).exportText(), exporter.exportText());
}

TEST_F(DefGzipRoundTripTest, GzipExportFollowsDanglingSymlinkChain)
{
  const auto link = temporary.path("link.def.gz");
  const auto intermediate = temporary.path("links/intermediate.def.gz");
  const auto target = temporary.path("targets/out.def.gz");
  std::filesystem::create_directory(intermediate.parent_path());
  std::filesystem::create_symlink("links/intermediate.def.gz", link);
  std::filesystem::create_symlink("../targets/out.def.gz", intermediate);

  EXPECT_THROW(exporter.write(link), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(target.parent_path()));
  std::filesystem::create_directory(target.parent_path());

  const DesignStore incomplete{tech, library.libraryRegistry()};
  EXPECT_THROW(DefDesignExporter(incomplete).write(link), std::logic_error);
  EXPECT_FALSE(std::filesystem::exists(target));

  exporter.write(link);
  ASSERT_TRUE(std::filesystem::is_symlink(link));
  ASSERT_TRUE(std::filesystem::is_symlink(intermediate));
  EXPECT_TRUE(std::filesystem::is_regular_file(target));
  EXPECT_TRUE(std::filesystem::equivalent(link, target));
}

TEST_F(DefGzipRoundTripTest, NewGzipDefMatchesPlainDefModeUnderRestrictiveUmask)
{
  const ScopedUmask umask(0077);
  const auto plain = temporary.path("out.def");
  const auto compressed = temporary.path("out.def.gz");
  exporter.write(plain);
  exporter.write(compressed);
  EXPECT_EQ(fs::status(compressed).permissions(), fs::status(plain).permissions());
}

TEST_F(DefGzipRoundTripTest, ReplacingGzipDefPreservesMode)
{
  const auto compressed = temporary.path("out.def.gz");
  exporter.write(compressed);
  const ScopedUmask umask(0077);
  for (const auto mode : {0640, 0644}) {
    const auto permissions = static_cast<fs::perms>(mode);
    fs::permissions(compressed, permissions);
    exporter.write(compressed);
    EXPECT_EQ(fs::status(compressed).permissions(), permissions);
  }
}

TEST_F(DefGzipRoundTripTest, RejectsReplacingReadOnlyGzipDef)
{
  if (::geteuid() == 0) {
    GTEST_SKIP() << "Root can write to read-only files";
  }

  const auto compressed = temporary.path("out.def.gz");
  exporter.write(compressed);
  const auto original = test::read(compressed);
  const auto original_inode = temporary.path("original.def.gz");
  fs::create_hard_link(compressed, original_inode);
  constexpr auto read_only = static_cast<fs::perms>(0444);
  fs::permissions(compressed, read_only);

  EXPECT_THROW(exporter.write(compressed), std::system_error);
  EXPECT_TRUE(fs::equivalent(compressed, original_inode));
  EXPECT_EQ(fs::status(compressed).permissions(), read_only);
  EXPECT_EQ(test::read(compressed), original);
}

#ifdef __linux__
TEST_F(DefGzipRoundTripTest, UserAttributeContainingAclDoesNotBlockReplacement)
{
  const auto compressed = temporary.write("user-attribute.def.gz", "old");
  const int result = ::setxattr(compressed.c_str(), "user.acl_note", "metadata", 8, 0);
  if (result == -1 && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
    GTEST_SKIP() << "Filesystem does not support user extended attributes";
  }
  ASSERT_EQ(result, 0) << std::strerror(errno);
  const auto permissions = fs::status(compressed).permissions();
  exporter.write(compressed);
  EXPECT_EQ(fs::status(compressed).permissions(), permissions);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter(restored).import(compressed);
  EXPECT_EQ(DefDesignExporter(restored).exportText(), exporter.exportText());
}

TEST_F(DefGzipRoundTripTest, ReplacingGzipDefPreservesAccessAclAndMode)
{
  const auto compressed = temporary.path("out.def.gz");
  exporter.write(compressed);
  const auto acl = readOnlyNamedUserAcl();
  const int result = ::setxattr(compressed.c_str(), kAccessAcl, &acl, sizeof(acl), 0);
  if (result == -1 && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
    GTEST_SKIP() << "Filesystem does not support POSIX access ACLs";
  }
  ASSERT_EQ(result, 0) << std::strerror(errno);

  std::array<char, sizeof(TestAcl)> original{};
  ASSERT_EQ(::getxattr(compressed.c_str(), kAccessAcl, original.data(), original.size()), original.size());
  const ScopedUmask umask(0077);
  exporter.write(compressed);

  std::array<char, sizeof(TestAcl)> replaced{};
  ASSERT_EQ(::getxattr(compressed.c_str(), kAccessAcl, replaced.data(), replaced.size()), replaced.size());
  EXPECT_EQ(replaced, original);
  EXPECT_EQ(fs::status(compressed).permissions(), static_cast<fs::perms>(0640));
}

TEST_F(DefGzipRoundTripTest, InheritsDefaultAclOnlyForNewGzipDef)
{
  const auto existing = temporary.path("existing.def.gz");
  exporter.write(existing);
  constexpr auto mode = static_cast<fs::perms>(0640);
  fs::permissions(existing, mode);
  const auto acl = readOnlyNamedUserAcl();
  const int result = ::setxattr(temporary.path(".").c_str(), kDefaultAcl, &acl, sizeof(acl), 0);
  if (result == -1 && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
    GTEST_SKIP() << "Filesystem does not support POSIX default ACLs";
  }
  ASSERT_EQ(result, 0) << std::strerror(errno);

  const ScopedUmask umask(0077);
  const auto plain = temporary.path("new.def");
  const auto compressed = temporary.path("new.def.gz");
  exporter.write(plain);
  exporter.write(compressed);
  EXPECT_EQ(fs::status(plain).permissions(), mode);
  EXPECT_EQ(fs::status(compressed).permissions(), mode);

  std::array<char, sizeof(TestAcl)> plain_acl{};
  std::array<char, sizeof(TestAcl)> compressed_acl{};
  ASSERT_EQ(::getxattr(plain.c_str(), kAccessAcl, plain_acl.data(), plain_acl.size()), plain_acl.size());
  ASSERT_EQ(::getxattr(compressed.c_str(), kAccessAcl, compressed_acl.data(), compressed_acl.size()), compressed_acl.size());
  EXPECT_EQ(compressed_acl, plain_acl);

  exporter.write(existing);
  EXPECT_EQ(fs::status(existing).permissions(), mode);
  EXPECT_EQ(::getxattr(existing.c_str(), kAccessAcl, nullptr, 0), -1);
  EXPECT_EQ(errno, ENODATA);
}
#endif

}  // namespace
}  // namespace eccdb
