#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <zlib.h>

#include <array>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "RoutedDefFixture.h"
#include "def/DefDesignExporter.h"
#include "session/ChipSession.h"

namespace {

namespace fs = std::filesystem;

enum class Fault
{
  kDuplicate,
  kGzipOpen,
  kSourceStat,
  kTemporaryStat,
  kOwner,
  kGroup,
  kRestoreOwner,
  kQuery,
  kUnsupported,
  kEmpty,
  kRead,
  kEmptyRead,
  kResize,
  kResizeMissing,
  kResizeEmpty,
  kSet,
  kNfs,
  kList,
  kListRead,
  kListResize,
  kUnknownAcl,
  kRemove,
  kMode
};

enum class File { kOther, kSource, kTemporary };

constexpr std::string_view kPosix = "system.posix_acl_access";
constexpr std::string_view kNfs = "system.nfs4_acl";
constexpr std::array<char, 5> kAcl{'a', 'c', 'l', '\0', 'x'};

struct Injection
{
  Injection(const fs::path& path, Fault fault)
      : source(fs::canonical(path)), prefix((source.parent_path() / ".eccdb-def.").string()), fault(fault)
  {
    active = this;
  }
  ~Injection() { active = nullptr; }
  Injection(const Injection&) = delete;
  Injection& operator=(const Injection&) = delete;

  static File file(int descriptor)
  {
    if (!active) return File::kOther;
    char link[64];
    std::snprintf(link, sizeof(link), "/proc/self/fd/%d", descriptor);
    char buffer[PATH_MAX];
    const auto size = ::readlink(link, buffer, sizeof(buffer));
    if (size < 0) return File::kOther;
    const std::string_view path(buffer, static_cast<std::size_t>(size));
    if (path == active->source.native()) return File::kSource;
    return path.starts_with(active->prefix) ? File::kTemporary : File::kOther;
  }

  static inline thread_local Injection* active = nullptr;
  fs::path source;
  std::string prefix;
  Fault fault;
  unsigned queries = 0;
  unsigned reads = 0;
  unsigned list_reads = 0;
  bool copied = false;
  bool restored_owner = false;
};

int failWith(int error)
{
  errno = error;
  return -1;
}

}

extern "C" {
int __real_fcntl(int, int, ...);
int __real_fstat(int, struct stat*);
int __real_fchown(int, uid_t, gid_t);
int __real_fchmod(int, mode_t);
ssize_t __real_fgetxattr(int, const char*, void*, size_t);
int __real_fsetxattr(int, const char*, const void*, size_t, int);
ssize_t __real_flistxattr(int, char*, size_t);
int __real_fremovexattr(int, const char*);
gzFile __real_gzdopen(int, const char*);

int __wrap_fcntl(int descriptor, int command, ...)
{
  if (command != F_DUPFD_CLOEXEC) {
    ADD_FAILURE() << "Unexpected gzip DEF descriptor operation: " << command;
    return failWith(EINVAL);
  }
  if (Injection::file(descriptor) == File::kTemporary && Injection::active->fault == Fault::kDuplicate) return failWith(EMFILE);
  va_list arguments;
  va_start(arguments, command);
  const int minimum = va_arg(arguments, int);
  va_end(arguments);
  return __real_fcntl(descriptor, command, minimum);
}

gzFile __wrap_gzdopen(int descriptor, const char* mode)
{
  if (Injection::file(descriptor) == File::kTemporary && Injection::active->fault == Fault::kGzipOpen) return nullptr;
  return __real_gzdopen(descriptor, mode);
}

int __wrap_fstat(int descriptor, struct stat* status)
{
  const auto file = Injection::file(descriptor);
  if (file == File::kOther) return __real_fstat(descriptor, status);
  const auto fault = Injection::active->fault;
  if ((file == File::kSource && fault == Fault::kSourceStat) || (file == File::kTemporary && fault == Fault::kTemporaryStat)) {
    return failWith(EIO);
  }
  if (__real_fstat(descriptor, status) != 0) return -1;
  if (file == File::kTemporary) {
    if (fault == Fault::kOwner || fault == Fault::kRestoreOwner) status->st_uid ^= 1;
    if (fault == Fault::kGroup) status->st_gid ^= 1;
  }
  return 0;
}

int __wrap_fchown(int descriptor, uid_t owner, gid_t group)
{
  if (Injection::file(descriptor) != File::kTemporary) return __real_fchown(descriptor, owner, group);
  auto& injection = *Injection::active;
  struct stat source{};
  if (::stat(injection.source.c_str(), &source) != 0) return -1;
  if (source.st_uid != owner || source.st_gid != group) return failWith(EINVAL);
  if (injection.fault != Fault::kRestoreOwner) return failWith(EPERM);
  injection.restored_owner = true;
  return 0;
}

int __wrap_fchmod(int descriptor, mode_t mode)
{
  if (Injection::file(descriptor) == File::kTemporary && Injection::active->fault == Fault::kMode) return failWith(EPERM);
  return __real_fchmod(descriptor, mode);
}

ssize_t __wrap_fgetxattr(int descriptor, const char* name, void* data, size_t capacity)
{
  if (Injection::file(descriptor) != File::kSource) return __real_fgetxattr(descriptor, name, data, capacity);
  auto& injection = *Injection::active;
  const auto fault = injection.fault;
  if (fault == Fault::kUnsupported) return failWith(ENOTSUP);
  if (fault == Fault::kEmpty) return 0;
  if (fault == Fault::kQuery) return failWith(EACCES);
  if (name != (fault == Fault::kNfs ? kNfs : kPosix)) return failWith(ENODATA);
  const bool growing = fault == Fault::kResize || fault == Fault::kResizeMissing || fault == Fault::kResizeEmpty;
  if (!growing && fault != Fault::kRead && fault != Fault::kEmptyRead && fault != Fault::kSet && fault != Fault::kNfs) {
    return failWith(ENODATA);
  }
  if (!data) {
    ++injection.queries;
    if (growing && injection.queries == 1) return 2;
    if (fault == Fault::kResizeMissing) return failWith(ENODATA);
    if (fault == Fault::kResizeEmpty) return 0;
    return kAcl.size();
  }
  ++injection.reads;
  if (fault == Fault::kRead) return failWith(EIO);
  if (fault == Fault::kEmptyRead) return 0;
  if (capacity < kAcl.size()) return failWith(ERANGE);
  std::memcpy(data, kAcl.data(), kAcl.size());
  return kAcl.size();
}

int __wrap_fsetxattr(int descriptor, const char* name, const void* data, size_t size, int flags)
{
  if (Injection::file(descriptor) != File::kTemporary) return __real_fsetxattr(descriptor, name, data, size, flags);
  auto& injection = *Injection::active;
  const auto expected = injection.fault == Fault::kNfs ? kNfs : kPosix;
  if (name != expected || flags != 0 || size != kAcl.size() || std::memcmp(data, kAcl.data(), size) != 0) return failWith(EINVAL);
  if (injection.fault == Fault::kSet) return failWith(EACCES);
  injection.copied = true;
  return 0;
}

ssize_t __wrap_flistxattr(int descriptor, char* data, size_t capacity)
{
  if (Injection::file(descriptor) != File::kSource) return __real_flistxattr(descriptor, data, capacity);
  auto& injection = *Injection::active;
  const auto fault = injection.fault;
  if (fault == Fault::kUnsupported) return failWith(ENOTSUP);
  if (fault == Fault::kList) return failWith(EIO);
  if (fault == Fault::kEmpty) return 0;
  constexpr char ordinary[] = "user.acl_note\0system.metadata";
  constexpr char unknown[] = "user.acl_note\0system.other_acl";
  const auto size = fault == Fault::kUnknownAcl ? sizeof(unknown) : sizeof(ordinary);
  if (!data) return fault == Fault::kListResize && injection.list_reads == 0 ? 2 : size;
  ++injection.list_reads;
  if (fault == Fault::kListRead) return failWith(EACCES);
  if (capacity < size) return failWith(ERANGE);
  std::memcpy(data, fault == Fault::kUnknownAcl ? unknown : ordinary, size);
  return size;
}

int __wrap_fremovexattr(int descriptor, const char* name)
{
  if (Injection::file(descriptor) != File::kTemporary || name != kPosix) return __real_fremovexattr(descriptor, name);
  if (Injection::active->fault == Fault::kRemove) return failWith(EPERM);
  if (Injection::active->fault == Fault::kUnsupported) return failWith(ENOTSUP);
  return 0;
}
}

namespace eccdb {
namespace {

class DefGzipOutputFailureTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    auto& global = session.design().globalStorage();
    global.setInfo({.name = "original", .database_units_per_micron = 1000});
    global.setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
    exporter.write(target);
    fs::permissions(target, static_cast<fs::perms>(0640));
    fs::create_hard_link(target, original);
    bytes = test::read(original);
    ASSERT_TRUE(bytes.starts_with("\x1f\x8b"));
    global.setInfo({.name = "replacement", .database_units_per_micron = 1000});
  }

  void checkOriginal() const
  {
    EXPECT_TRUE(fs::equivalent(original, target));
    EXPECT_EQ(test::read(target), bytes);
    EXPECT_EQ(fs::status(target).permissions(), static_cast<fs::perms>(0640));
    EXPECT_EQ(std::distance(fs::directory_iterator(target.parent_path()), fs::directory_iterator()), 2);
  }

  void failReplacement(Fault fault, int error, std::string_view stage) const
  {
    SCOPED_TRACE(stage);
    try {
      Injection active(target, fault);
      exporter.write(target);
      FAIL() << "Unexpectedly replaced the existing design";
    } catch (const std::system_error& failure) {
      EXPECT_EQ(failure.code(), std::error_code(error, std::generic_category()));
      EXPECT_TRUE(std::string_view(failure.what()).starts_with(std::string(stage) + target.string())) << failure.what();
    }
    checkOriginal();
  }

  void checkReplacement(fs::perms mode) const
  {
    EXPECT_FALSE(fs::equivalent(original, target));
    EXPECT_EQ(test::read(original), bytes);
    EXPECT_EQ(fs::status(target).permissions(), mode);
    EXPECT_EQ(std::distance(fs::directory_iterator(target.parent_path()), fs::directory_iterator()), 2);
    std::unique_ptr<gzFile_s, decltype(&gzclose)> gzip(gzopen(target.c_str(), "rb"), gzclose);
    ASSERT_TRUE(gzip);
    ASSERT_EQ(gzdirect(gzip.get()), 0);
    const auto expected = exporter.exportText();
    std::string decoded(expected.size() + 1, '\0');
    ASSERT_EQ(gzread(gzip.get(), decoded.data(), decoded.size()), expected.size());
    EXPECT_TRUE(gzeof(gzip.get()));
    EXPECT_EQ(gzclose(gzip.release()), Z_OK);
    decoded.resize(expected.size());
    EXPECT_EQ(decoded, expected);
  }

  test::TemporaryDirectory directory;
  const fs::path target = directory.path("target.def.gz");
  const fs::path original = directory.path("saved.def.gz");
  ChipSession session;
  const DefDesignExporter exporter{session.design()};
  std::string bytes;
};

TEST_F(DefGzipOutputFailureTest, DescriptorDuplicationFailurePreservesOriginalAndAllowsRetry)
{
  failReplacement(Fault::kDuplicate, EMFILE, "cannot duplicate temporary gzip DEF output for ");
  exporter.write(target);
  checkReplacement(static_cast<fs::perms>(0640));
}

TEST_F(DefGzipOutputFailureTest, StatOwnershipAndModeErrorsPreserveTheOldInode)
{
  failReplacement(Fault::kSourceStat, EIO, "cannot stat gzip DEF output: ");
  failReplacement(Fault::kTemporaryStat, EIO, "cannot stat temporary gzip DEF output for ");
  failReplacement(Fault::kOwner, EPERM, "cannot preserve ownership of gzip DEF output: ");
  failReplacement(Fault::kGroup, EPERM, "cannot preserve ownership of gzip DEF output: ");
  failReplacement(Fault::kMode, EPERM, "cannot preserve permissions of gzip DEF output: ");
  {
    Injection active(target, Fault::kRestoreOwner);
    exporter.write(target);
    EXPECT_TRUE(active.restored_owner);
  }
  checkReplacement(static_cast<fs::perms>(0640));
}

TEST_F(DefGzipOutputFailureTest, AclQueryReadResizeAndWriteFailuresRollBack)
{
  failReplacement(Fault::kQuery, EACCES, "cannot query access ACL of gzip DEF output: ");
  failReplacement(Fault::kRead, EIO, "cannot read access ACL of gzip DEF output: ");
  failReplacement(Fault::kEmptyRead, EINVAL, "cannot read access ACL of gzip DEF output: ");
  failReplacement(Fault::kResizeMissing, ENODATA, "cannot read resized access ACL of gzip DEF output: ");
  failReplacement(Fault::kResizeEmpty, EINVAL, "cannot read resized access ACL of gzip DEF output: ");
  failReplacement(Fault::kSet, EACCES, "cannot preserve access ACL of gzip DEF output: ");
}

TEST_F(DefGzipOutputFailureTest, AclListAndRemovalFailuresLeaveNoTemporaryFiles)
{
  failReplacement(Fault::kList, EIO, "cannot list extended attributes of gzip DEF output: ");
  failReplacement(Fault::kListRead, EACCES, "cannot list extended attributes of gzip DEF output: ");
  failReplacement(Fault::kRemove, EPERM, "cannot remove inherited access ACL of gzip DEF output: ");
  for (const auto& [fault, stage] : {std::pair{Fault::kGzipOpen, "cannot open gzip DEF output: "},
                                     std::pair{Fault::kUnknownAcl, "cannot preserve filesystem ACL of gzip DEF output: "}}) {
    try {
      Injection active(target, fault);
      exporter.write(target);
      FAIL() << stage;
    } catch (const std::runtime_error& failure) {
      EXPECT_EQ(failure.what(), std::string(stage) + target.string());
    }
    checkOriginal();
  }
}

TEST_F(DefGzipOutputFailureTest, RetriesResizedPosixAclAndFallsBackToNfsAcl)
{
  for (const auto fault : {Fault::kResize, Fault::kNfs}) {
    fs::permissions(target, static_cast<fs::perms>(0600));
    {
      Injection active(target, fault);
      exporter.write(target);
      EXPECT_TRUE(active.copied);
      EXPECT_EQ(active.queries, fault == Fault::kResize ? 2u : 1u);
      EXPECT_EQ(active.reads, active.queries);
    }
    checkReplacement(static_cast<fs::perms>(0600));
  }
}

TEST_F(DefGzipOutputFailureTest, RestoresModeAfterEmptyUnsupportedOrResizedAttributeLists)
{
  for (const auto fault : {Fault::kEmpty, Fault::kUnsupported, Fault::kListResize}) {
    {
      Injection active(target, fault);
      exporter.write(target);
      EXPECT_EQ(active.list_reads, fault == Fault::kListResize ? 2u : 0u);
      EXPECT_FALSE(active.copied);
    }
    checkReplacement(static_cast<fs::perms>(0640));
  }
}

}
}
