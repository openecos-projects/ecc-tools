// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <atomic>
#include <mutex>
#include <stdexcept>

namespace eccdb {

class DesignAccess
{
 public:
  class WriteGuard
  {
   public:
    explicit WriteGuard(DesignAccess& access) : _access(access), _lock(access._mutex)
    {
      _access.checkWritable();
      ++_access._write_depth;
    }

    ~WriteGuard() { --_access._write_depth; }

   private:
    DesignAccess& _access;
    std::unique_lock<std::recursive_mutex> _lock;
  };

  class ReadFreezeGuard
  {
   public:
    explicit ReadFreezeGuard(const DesignAccess& access) : _access(access)
    {
      std::lock_guard lock(access._mutex);
      if (access._write_depth != 0)
        throw std::logic_error("cannot freeze during a design write");
      access._readers.fetch_add(1, std::memory_order_release);
    }

    ~ReadFreezeGuard() { _access._readers.fetch_sub(1, std::memory_order_release); }
    ReadFreezeGuard(const ReadFreezeGuard&) = delete;
    ReadFreezeGuard& operator=(const ReadFreezeGuard&) = delete;

   private:
    const DesignAccess& _access;
  };

  void checkWritable() const
  {
    if (_readers.load(std::memory_order_acquire) != 0)
      throw std::logic_error("design is frozen for parallel reads");
  }

 private:
  mutable std::recursive_mutex _mutex;
  mutable std::atomic<unsigned> _readers{0};
  unsigned _write_depth = 0;
};

}  // namespace eccdb
