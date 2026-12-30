// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <zlib.h>

#ifdef __linux__
#include <sys/xattr.h>
#endif

#include <atomic>
#include <cerrno>
#include <ostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "def/DefDesignExporter.h"
#include "def/detail/GzipDef.h"
#include "detail/GzipStreamBuf.h"

namespace eccdb::def_detail {
namespace {

namespace fs = std::filesystem;

void writeGzipStream(const DefDesignExporter& exporter, const fs::path& path, gzFile file)
{
  if (file == nullptr) {
    throw std::runtime_error("cannot open gzip DEF output: " + path.string());
  }
  io_detail::GzipOutputBuffer buffer(file);
  std::ostream output(&buffer);
  exporter.write(output);
  if (!buffer.finish() || !output) {
    throw std::runtime_error("failed to finish gzip DEF output: " + path.string());
  }
}

fs::path resolveDanglingTarget(const fs::path& path)
{
  // status() detects existing loops. Bound the walk in case a link changes during resolution.
  constexpr int max_symlink_hops = 40;
  auto destination = path;
  for (int hops = 0; hops < max_symlink_hops; ++hops) {
    destination = destination.parent_path() / fs::read_symlink(destination);
    if (!fs::is_symlink(fs::symlink_status(destination))) {
      return destination;
    }
  }
  throw fs::filesystem_error("cannot resolve gzip DEF output", path, std::make_error_code(std::errc::too_many_symbolic_link_levels));
}

class FileDescriptor
{
 public:
  explicit FileDescriptor(int fd) : _fd(fd) {}
  ~FileDescriptor()
  {
    if (_fd != -1) {
      ::close(_fd);
    }
  }
  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;

  int get() const { return _fd; }
  int release() { return std::exchange(_fd, -1); }

 private:
  int _fd;
};

[[noreturn]] void throwFileError(const char* action, const fs::path& path, int error = errno)
{
  throw std::system_error(error, std::generic_category(), action + path.string());
}

int openTemporaryFile(const fs::path& destination, [[maybe_unused]] int mode, fs::path& temporary)
{
  constexpr int max_attempts = 64;
  static std::atomic<unsigned long> sequence{0};
  std::random_device random;
  const auto parent = destination.parent_path();
  const auto prefix = ".eccdb-def." + std::to_string(::getpid()) + ".";
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    const auto number = sequence.fetch_add(1, std::memory_order_relaxed);
    temporary = parent / (prefix + std::to_string(number) + "." + std::to_string(random()));
#ifdef _WIN32
    const int fd = ::_wopen(temporary.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
#else
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
#endif
    if (fd != -1) {
      return fd;
    }
    if (errno != EEXIST) {
      throwFileError("cannot create temporary gzip DEF output: ", temporary);
    }
  }
  throwFileError("cannot create temporary gzip DEF output for ", destination, EEXIST);
}

#ifdef __linux__
bool isMissingOrUnsupportedAcl(int error)
{
  return error == ENODATA || error == ENOTSUP || error == EOPNOTSUPP;
}

bool tryCopyAclXattr(const fs::path& destination, int existing_fd, int fd, const char* acl_name)
{
  auto acl_size = ::fgetxattr(existing_fd, acl_name, nullptr, 0);
  if (acl_size <= 0) {
    if (acl_size == -1 && !isMissingOrUnsupportedAcl(errno)) {
      throwFileError("cannot query access ACL of gzip DEF output: ", destination);
    }
    return false;
  }

  std::vector<char> acl(acl_size);
  acl_size = ::fgetxattr(existing_fd, acl_name, acl.data(), acl.size());
  if (acl_size == -1 && errno == ERANGE) {
    const auto new_size = ::fgetxattr(existing_fd, acl_name, nullptr, 0);
    if (new_size <= 0) {
      throwFileError("cannot read resized access ACL of gzip DEF output: ", destination, new_size == 0 ? EINVAL : errno);
    }
    acl.resize(new_size);
    acl_size = ::fgetxattr(existing_fd, acl_name, acl.data(), acl.size());
  }
  if (acl_size <= 0) {
    throwFileError("cannot read access ACL of gzip DEF output: ", destination, acl_size == 0 ? EINVAL : errno);
  }
  if (::fsetxattr(fd, acl_name, acl.data(), acl_size, 0) != 0) {
    throwFileError("cannot preserve access ACL of gzip DEF output: ", destination);
  }
  return true;
}

void rejectUnsupportedAclXattrs(const fs::path& destination, int existing_fd)
{
  std::vector<char> names;
  ssize_t size;
  do {
    size = ::flistxattr(existing_fd, nullptr, 0);
    if (size <= 0) {
      break;
    }
    names.resize(size);
    size = ::flistxattr(existing_fd, names.data(), names.size());
  } while (size == -1 && errno == ERANGE);
  if (size == -1 && errno != ENOTSUP && errno != EOPNOTSUPP) {
    throwFileError("cannot list extended attributes of gzip DEF output: ", destination);
  }
  for (ssize_t offset = 0; offset < size;) {
    const std::string_view name(names.data() + offset);
    if (name.starts_with("system.") && name.find("acl") != std::string_view::npos) {
      throw std::runtime_error("cannot preserve filesystem ACL of gzip DEF output: " + destination.string());
    }
    offset += name.size() + 1;
  }
}
#endif

#ifndef _WIN32
void copyAccessControls(const fs::path& destination, int existing_fd, int fd)
{
  struct stat dest_stat;
  if (::fstat(existing_fd, &dest_stat) != 0) {
    throwFileError("cannot stat gzip DEF output: ", destination);
  }
  struct stat temp_stat;
  if (::fstat(fd, &temp_stat) != 0) {
    throwFileError("cannot stat temporary gzip DEF output for ", destination);
  }
  if ((dest_stat.st_uid != temp_stat.st_uid || dest_stat.st_gid != temp_stat.st_gid)
      && ::fchown(fd, dest_stat.st_uid, dest_stat.st_gid) != 0) {
    throwFileError("cannot preserve ownership of gzip DEF output: ", destination);
  }

#ifdef __linux__
  constexpr char posix_acl[] = "system.posix_acl_access";
  if (tryCopyAclXattr(destination, existing_fd, fd, posix_acl) || tryCopyAclXattr(destination, existing_fd, fd, "system.nfs4_acl")) {
    return;
  }
  rejectUnsupportedAclXattrs(destination, existing_fd);
  // chmod can widen the mask of an inherited ACL, so remove it before restoring the mode.
  if (::fremovexattr(fd, posix_acl) != 0 && !isMissingOrUnsupportedAcl(errno)) {
    throwFileError("cannot remove inherited access ACL of gzip DEF output: ", destination);
  }
#endif
  if (::fchmod(fd, dest_stat.st_mode & 0777) != 0) {
    throwFileError("cannot preserve permissions of gzip DEF output: ", destination);
  }
}
#endif

}  // namespace

void writeGzipDef(const DefDesignExporter& exporter, const fs::path& path)
{
  const auto link_status = fs::symlink_status(path);
  const bool is_symlink = fs::is_symlink(link_status);
  const auto target_status = is_symlink ? fs::status(path) : link_status;
  const bool replacing = fs::exists(target_status);
  if (replacing && !fs::is_regular_file(target_status)) {
    writeGzipStream(exporter, path, io_detail::openGzip(path, "wb"));
    return;
  }

  auto destination = path;
  if (is_symlink) {
    destination = replacing ? fs::canonical(path) : resolveDanglingTarget(path);
  }
#ifndef _WIN32
  FileDescriptor existing_fd(replacing ? ::open(destination.c_str(), O_WRONLY | O_CLOEXEC) : -1);
  if (replacing && existing_fd.get() == -1) {
    throwFileError("cannot open gzip DEF output for writing: ", destination);
  }
#endif
  fs::path temporary;
  FileDescriptor output_fd(openTemporaryFile(destination, replacing ? 0600 : 0666, temporary));
  try {
    {
#ifndef _WIN32
      FileDescriptor access_fd(replacing ? ::fcntl(output_fd.get(), F_DUPFD_CLOEXEC, 0) : -1);
      if (replacing && access_fd.get() == -1) {
        throwFileError("cannot duplicate temporary gzip DEF output for ", destination);
      }
#endif
      gzFile file = gzdopen(output_fd.get(), "wb");
      if (file != nullptr) {
        output_fd.release();  // zlib closes the descriptor.
      }
      writeGzipStream(exporter, path, file);
#ifndef _WIN32
      if (replacing) {
        copyAccessControls(destination, existing_fd.get(), access_fd.get());
      }
#endif
    }
#ifdef _WIN32
    // ReplaceFileW preserves the original file's ACL on a successful replacement.
    if (replacing) {
      if (!::ReplaceFileW(destination.c_str(), temporary.c_str(), nullptr, 0, nullptr, nullptr)) {
        throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(), "cannot replace gzip DEF output");
      }
    } else {
      fs::rename(temporary, destination);
    }
#else
    fs::rename(temporary, destination);
#endif
  } catch (...) {
    std::error_code ignored;
    fs::remove(temporary, ignored);
    throw;
  }
}

}  // namespace eccdb::def_detail
