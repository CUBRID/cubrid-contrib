/*
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#ifndef CUB_VOLMAP_STORAGE_FD_CACHE_HPP_
#define CUB_VOLMAP_STORAGE_FD_CACHE_HPP_

#include <array>
#include <atomic>
#include <mutex>
#include <sys/types.h>

namespace cub_volmap
{
  class Volume;

  /* 2-slot MRU read-only file descriptor budget for batch mode,
   * switching to RLIMIT_NOFILE-bounded pinned-fd mode for multi-threaded interactive TUI. */
  class FdCache
  {
    public:
      static constexpr int kMaxOpenFds = 2;

      FdCache () = default;

      void setPinned (bool pinned) noexcept;
      bool isPinned () const noexcept { return pinned_; }
      int pinOverflowCount () const noexcept { return pinOverflowCount_.load (std::memory_order_relaxed); }

      int acquire (Volume &vol);
      ssize_t preadVolume (Volume &vol, void *buf, size_t len, off_t off);
      void release (Volume &vol) noexcept;

    private:
      std::array<Volume *, kMaxOpenFds> slots_{nullptr, nullptr};
      bool pinned_ = false;
      int maxPinned_ = 512;
      int pinnedCount_ = 0;
      std::atomic<int> pinOverflowCount_{0};
      std::mutex pinMx_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_FD_CACHE_HPP_
