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

#ifndef CUB_VOLMAP_STORAGE_FILE_REGISTRY_HPP_
#define CUB_VOLMAP_STORAGE_FILE_REGISTRY_HPP_

#include <atomic>
#include <cstddef>
#include <vector>

#include "ondisk/CubridHeaders.hpp"
#include "storage/FileEntry.hpp"

namespace cub_volmap
{
  /* Owns all discovered FileEntry objects with O(1) open-addressed (volid, fileid) lookup,
   * tombstone slot reuse, and shadow double-buffering so UI reads stay isolated from worker
   * refresh mutations until the frame-boundary swap. */
  class FileRegistry
  {
    public:
      FileRegistry ();

      void reserve ();

      /* Read-side API (used by UI / reporters / analyzers). */
      void setQuiet (bool q) noexcept { quiet_ = q; }
      bool overflowed () const noexcept { return read_.overflowWarned; }
      int find (INT16 volid, INT32 fileid) const noexcept;
      int count () const noexcept { return read_.pubCount.load (std::memory_order_acquire); }
      int activeCount () const noexcept;

      FileEntry &at (int idx) noexcept { return read_.files[static_cast<size_t> (idx)]; }
      const FileEntry &at (int idx) const noexcept { return read_.files[static_cast<size_t> (idx)]; }

      FileEntry &operator[] (int idx) noexcept { return at (idx); }
      const FileEntry &operator[] (int idx) const noexcept { return at (idx); }

      int trackerSelfIndex () const noexcept { return read_.trackerSelf; }

      /* Write-side API (used by FileDiscovery during scan and shadow refresh). */
      int add (const FILE_HEADER &fhead) { return writeAdd (fhead); }

      int writeFind (INT16 volid, INT32 fileid) const noexcept;
      int writeAdd (const FILE_HEADER &fhead);
      void writeInvalidate (int idx) noexcept;
      int writeCount () const noexcept { return static_cast<int> (write_->files.size ()); }
      bool writeIsFull () const noexcept { return write_->freeList.empty () && writeCount () >= kMaxFiles; }
      FileEntry &writeAt (int idx) noexcept
      {
	markDirty (idx);
	return write_->files[static_cast<size_t> (idx)];
      }
      const FileEntry &writeAt (int idx) const noexcept { return write_->files[static_cast<size_t> (idx)]; }
      int writeTrackerSelfIndex () const noexcept { return write_->trackerSelf; }
      void setWriteTrackerSelfIndex (int idx) noexcept { write_->trackerSelf = idx; }

      /* Shadow double-buffer lifecycle (called around refreshAndPublish & progressive scan). */
      bool prepareShadow ();
      bool isShadowActive () const noexcept { return shadowActive_; }
      void copyShadowToRead ();
      size_t lastCopyShadowBytes () const noexcept { return lastCopyShadowBytes_; }
      void commitShadow () noexcept;
      void useReadAsWrite () noexcept
      {
	shadowActive_ = false;
	write_ = &read_;
	clearDirtyTracking ();
      }

    private:
      struct Table
      {
	std::vector<FileEntry> files;
	std::vector<int> index; // 0 = empty, -1 = tombstone, k + 1 = files[k]
	size_t indexMask = 0;
	size_t tombstones = 0;
	std::vector<int> freeList;
	int trackerSelf = -1;
	bool overflowWarned = false;
	std::atomic<int> pubCount{0};
      };

      static size_t hashKey (INT16 volid, INT32 fileid) noexcept;
      static void ensureIndexAllocated (Table &t);
      static void indexPut (Table &t, int k, FileRegistry *track = nullptr) noexcept;
      static void rebuildIndex (Table &t) noexcept;
      static int findIn (const Table &t, INT16 volid, INT32 fileid) noexcept;
      static void copyWorkerEntry (FileEntry &dst, const FileEntry &src);
      void markDirty (int idx) noexcept;
      void markIndexSlotDirty (size_t slot) noexcept;
      void clearDirtyTracking () noexcept;

      Table read_;
      Table shadow_;
      Table *write_ = &read_;
      bool shadowActive_ = false;
      bool quiet_ = false;

      /* Incremental shadow dirty tracking (owned by Worker A when shadowActive_). */
      std::vector<unsigned char> dirtyMarks_;
      std::vector<int> dirtyIndices_;
      std::vector<size_t> dirtyIndexSlots_;
      bool indexRebuilt_ = false;
      bool freeListDirty_ = false;
      size_t lastCopyShadowBytes_ = 0;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_FILE_REGISTRY_HPP_
