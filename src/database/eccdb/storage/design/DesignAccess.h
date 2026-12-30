// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <atomic>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace eccdb {

class DesignAccess
{
 public:
  class WriteGuard
  {
   public:
    WriteGuard() = default;
    explicit WriteGuard(DesignAccess& access) : WriteGuard(access, std::unique_lock{access._mutex}) {}
    WriteGuard(const WriteGuard&) = delete;
    WriteGuard& operator=(const WriteGuard&) = delete;

    WriteGuard(WriteGuard&& other) noexcept : _access(std::exchange(other._access, nullptr)), _lock(std::move(other._lock)) {}

    WriteGuard& operator=(WriteGuard&& other) noexcept
    {
      if (this != &other) {
        if (_access != nullptr)
          --_access->_write_depth;
        _lock = std::move(other._lock);
        _access = std::exchange(other._access, nullptr);
      }
      return *this;
    }

    ~WriteGuard()
    {
      if (_access != nullptr)
        --_access->_write_depth;
    }

   private:
    friend class DesignAccess;

    WriteGuard(DesignAccess& access, std::unique_lock<std::recursive_mutex> lock) : _access(&access), _lock(std::move(lock))
    {
      _access->checkWritable();
      ++_access->_write_depth;
    }

    DesignAccess* _access = nullptr;
    std::unique_lock<std::recursive_mutex> _lock;
  };

  [[nodiscard]] std::optional<WriteGuard> tryWriteGuard()
  {
    std::unique_lock lock(_mutex, std::try_to_lock);
    if (!lock.owns_lock())
      return std::nullopt;
    return WriteGuard{*this, std::move(lock)};
  }

  void waitForWriteTurn() const { std::lock_guard wait(_mutex); }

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
