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
#include <system_error>
#include <utility>

#include "ComplexDefFixture.h"
#include "RoutedDefFixture.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"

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
