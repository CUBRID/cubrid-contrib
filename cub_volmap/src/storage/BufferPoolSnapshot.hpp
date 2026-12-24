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

#ifndef CUB_VOLMAP_STORAGE_BUFFER_POOL_SNAPSHOT_HPP_
#define CUB_VOLMAP_STORAGE_BUFFER_POOL_SNAPSHOT_HPP_

#include <cstdint>
#include <ctime>
#include <string>
#include <sys/types.h>
#include <vector>

#include "ondisk/CubridHeaders.hpp"

namespace cub_volmap
{
  class VolumeRepository;

  /* On-disk 32-byte record contract shared with cub_top --bcb-dump (CBCBMAP1). */
  struct BufmapRecord
  {
    INT16 volid;
    INT16 zone;
    INT32 pageid;
    UINT32 flags;
    INT32 hdrOk;
    UINT64 pageLsa;
    UINT64 oldestLsa;
  };
  static_assert (sizeof (BufmapRecord) == 32, "BufmapRecord must match 32-byte CBCBMAP1 wire format");

  constexpr uint32_t kBufrecDirty = 0x80000000u;
  constexpr uint32_t kBufrecFlushing = 0x40000000u;
  constexpr uint32_t kBufrecUnflushed = (kBufrecDirty | kBufrecFlushing);

  /* Manages loading, mtime-based reloading, binary search, and per-volume mapping
   * of cub_top --bcb-dump snapshots. */
  class BufferPoolSnapshot
  {
    public:
      void configure (std::string path, std::string dbName);

      bool hasPath () const noexcept { return !path_.empty (); }
      bool isLoaded () const noexcept { return loaded_; }
      bool isEnabled () const noexcept { return enabled_; }
      void setEnabled (bool on) noexcept { enabled_ = on; }
      bool toggle () noexcept
      {
	enabled_ = !enabled_;
	return enabled_;
      }

      bool load (VolumeRepository &vols);
      bool reloadIfChanged (VolumeRepository &vols);
      bool remapIfNeeded (VolumeRepository &vols);
      bool syncWithVolumes (VolumeRepository &vols);
      const BufmapRecord *find (INT16 volid, PAGEID pageid) const noexcept;
      std::string summary () const;

      int64_t timestamp () const noexcept { return ts_; }
      long numBuffers () const noexcept { return nbuf_; }
      long numRecords () const noexcept { return static_cast<long> (recs_.size ()); }
      long numDirty () const noexcept { return dirty_; }
      uint64_t logAppendLsa () const noexcept { return logAppend_; }
      uint64_t logFlushedLsa () const noexcept { return logNxio_; }
      uint64_t logEofLsa () const noexcept { return logEof_; }
      uint64_t oldestDirtyLsa () const noexcept { return oldest_; }

    private:
      void clearSnapshot (VolumeRepository &vols) noexcept;
      bool applyToVolumes (VolumeRepository &vols);
      void recomputeFreed (VolumeRepository &vols);

      std::string path_;
      std::string dbName_;
      bool enabled_ = false;
      bool loaded_ = false;
      bool lastLoadOom_ = false;
      bool hasAttemptMtime_ = false;
      struct timespec mtim_{0, 0};
      off_t fileSize_ = -1;
      ino_t fileIno_ = 0;

      int64_t ts_ = 0;
      long nbuf_ = 0;
      long dirty_ = 0;
      uint64_t logAppend_ = 0;
      uint64_t logNxio_ = 0;
      uint64_t logEof_ = 0;
      uint64_t oldest_ = 0;
      std::string snapshotDb_;
      std::vector<BufmapRecord> recs_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_BUFFER_POOL_SNAPSHOT_HPP_
