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

#ifndef CUB_VOLMAP_STORAGE_VOLUME_HPP_
#define CUB_VOLMAP_STORAGE_VOLUME_HPP_

#include <atomic>
#include <cstdint>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "ondisk/CubridHeaders.hpp"
#include "storage/VolumeLayout.hpp"

namespace cub_volmap
{
  class FdCache;

  /* Double-buffered per-sector metadata arrays (read side vs. shadow write side). */
  struct SectorBuffers
  {
    std::vector<unsigned char> stab; // 1 byte per sector: reserved bit
    std::vector<int> owner;          // sector -> discovered file index, -1 unknown
    std::vector<int> alloc;                 // sector -> allocated page count (L2)
    std::vector<uint64_t> pagebm;           // sector -> page allocation bitmap (LSB = first page)
    std::vector<unsigned char> ownerUnverified; // 1 when owner came from skipped-header fallback

    void allocate (size_t nsect);
    void grow (size_t nsect);
    void resetForRefresh ();
    bool empty () const noexcept { return stab.empty (); }
    void swap (SectorBuffers &other) noexcept;
  };

  struct ResidencyData
  {
    /* Compact residency storage: 4-bit packed per DB page (2 pages/byte when sub <= 15,
     * else 1 byte/page) + sector-level uint64_t prefix sums (~40MB for a 1TB 16KB-page volume). */
    std::vector<unsigned char> respg;
    std::vector<uint64_t> resSectPrefix; // prefix sums per sector (nsect + 1)
    size_t pageCount = 0;
    long resTotal = 0;
    bool packed4 = false;
    bool untrusted = false;

    bool available () const noexcept { return pageCount > 0 && !respg.empty (); }
    void clear () noexcept
    {
      respg.clear ();
      resSectPrefix.clear ();
      pageCount = 0;
      resTotal = 0;
      packed4 = false;
    }
    int pageRes (size_t pg) const noexcept
    {
      if (pg >= pageCount || respg.empty ())
	{
	  return 0;
	}
      if (packed4)
	{
	  const unsigned char b = respg[pg >> 1];
	  return ((pg & 1) == 0) ? (b & 0x0F) : ((b >> 4) & 0x0F);
	}
      return static_cast<int> (respg[pg]);
    }
    uint64_t rangeRes (size_t p0, size_t pe) const noexcept
    {
      if (pe > pageCount)
	{
	  pe = pageCount;
	}
      if (p0 >= pe || respg.empty ())
	{
	  return 0;
	}
      const size_t s0 = p0 / static_cast<size_t> (kSectNPages);
      const size_t s1 = pe / static_cast<size_t> (kSectNPages);
      if (resSectPrefix.empty () || s0 == s1)
	{
	  uint64_t sum = 0;
	  for (size_t p = p0; p < pe; p++)
	    {
	      sum += static_cast<uint64_t> (pageRes (p));
	    }
	  return sum;
	}
      uint64_t sum = 0;
      size_t cur = p0;
      const size_t rem0 = cur % static_cast<size_t> (kSectNPages);
      size_t fullStartSect = s0;
      if (rem0 != 0)
	{
	  const size_t end0 = (s0 + 1) * static_cast<size_t> (kSectNPages);
	  while (cur < end0 && cur < pe)
	    {
	      sum += static_cast<uint64_t> (pageRes (cur++));
	    }
	  fullStartSect = s0 + 1;
	}
      const size_t fullEndSect = pe / static_cast<size_t> (kSectNPages);
      if (fullEndSect > fullStartSect && fullEndSect < resSectPrefix.size ())
	{
	  sum += resSectPrefix[fullEndSect] - resSectPrefix[fullStartSect];
	  cur = fullEndSect * static_cast<size_t> (kSectNPages);
	}
      while (cur < pe)
	{
	  sum += static_cast<uint64_t> (pageRes (cur++));
	}
      return sum;
    }
  };

  struct VolumeBufmapData
  {
    std::vector<unsigned char> bufpg;      // 0 not in pool, 1 clean, 2 unflushed
    std::vector<unsigned int> bufPrefix;   // prefix sums of (bufpg != 0)
    std::vector<unsigned int> dirtyPrefix; // prefix sums of (bufpg == 2)
    long total = 0;
    long dirty = 0;    // unflushed: DIRTY or FLUSHING
    long flushing = 0; // FLUSHING
    long freed = 0;    // buffered but not allocated on disk

    bool available () const noexcept { return !bufpg.empty (); }
  };

  struct DeepScanStats
  {
    int64_t freeBytes = 0;
    int64_t dataPages = 0;
    int64_t recs = 0;
    int64_t fwdSlots = 0;
    int64_t slots = 0;
    int64_t tdeSkipped = 0;
    int64_t corruptPages = 0;
    int64_t cacheReturned = 0;
    int64_t cacheKept = 0;
  };

  enum class SkipCause
  {
    Unreadable = 0,
    Damaged,
    Unrecognized,
    Unsupported
  };

  struct OpenError
  {
    SkipCause cause = SkipCause::Unreadable;
    std::string message;
  };

  /* Represents a single CUBRID volume file (permanent or temporary).
   * Non-copyable, owned via unique_ptr in VolumeRepository so pointer identity
   * (e.g. in FdCache) stays stable across vector growth. */
  class Volume
  {
    public:
      Volume (std::string path, FdCache &fdCache);
      ~Volume ();

      Volume (const Volume &) = delete;
      Volume &operator= (const Volume &) = delete;

      bool openAndParse (VolumeLayout layout, const VersionMatch &verMatch, int expectedVolId, OpenError &errOut);

      /* Low-level read-only I/O (via FdCache). */
      int fd ();
      int rawFd () const noexcept { return fd_.load (std::memory_order_acquire); }
      void setRawFd (int fd) noexcept { fd_.store (fd, std::memory_order_release); }
      bool readIoPage (PAGEID pageid, char *buf);
      ssize_t readRaw (void *buf, size_t len, off_t offset);
      bool readSectorTable ();
      bool refreshHeaderForWrite (bool *oomOut = nullptr);
      DKNSECTS writeNSectTotal () const noexcept { return (write_ == &shadow_) ? writeNsectTotal_ : nsectTotal_; }
      bool sameInode (const struct stat &st) const noexcept
      {
	return inodeNum_ != 0 && st.st_dev == inodeDev_ && st.st_ino == inodeNum_;
      }

      /* OS page-cache residency (mincore). */
      bool mincoreTrusted ();
      bool sampleResidency (ResidencyData &out);
      void commitResidency (ResidencyData &&in) noexcept;
      unsigned residencyGen () const noexcept { return residencyGen_; }
      bool readResidency ();

      /* Shadow double-buffer management for lock-free UI rendering during refresh & progressive scan. */
      bool prepareShadowBuffers (bool &newlyCreated);
      bool prepareProgressiveShadow ();
      void preserveReadIntoWrite () noexcept;
      void copyShadowToRead () noexcept;
      void commitShadowBuffers () noexcept;
      void useReadAsWrite () noexcept { write_ = &read_; }
      bool refreshSkipped () const noexcept { return refreshSkipped_; }
      void setRefreshSkipped (bool v) noexcept { refreshSkipped_ = v; }
      bool fdPinOverflowRecorded () const noexcept { return fdPinOverflowRecorded_; }
      void setFdPinOverflowRecorded (bool v) noexcept { fdPinOverflowRecorded_ = v; }

      /* TDE page deduplicated counter. */
      void recordTdePage (DKNSECTS sect, int pageInSect);

      /* High-water mark recomputation. */
      void updateHwm () noexcept;

      /* Accessors. */
      uint64_t instanceId () const noexcept { return instanceId_; }
      const std::string &path () const noexcept { return path_; }
      dev_t inodeDev () const noexcept { return inodeDev_; }
      ino_t inodeNum () const noexcept { return inodeNum_; }
      INT16 volId () const noexcept { return volid_; }
      INT16 ioPageSize () const noexcept { return iopagesize_; }
      int userSize () const noexcept { return userSize_; }
      DKNSECTS nSectTotal () const noexcept { return nsectTotal_; }
      long totalPages () const noexcept { return static_cast<long> (nsectTotal_) * kSectNPages; }
      DKNPAGES stabNPages () const noexcept { return stabNPages_; }
      PAGEID stabFirst () const noexcept { return stabFirst_; }
      PAGEID sysLastPage () const noexcept { return sysLastPage_; }
      PAGEID hwmPage () const noexcept { return hwmPage_; }
      DB_VOLPURPOSE purpose () const noexcept { return purpose_; }
      INT32 storageFormat () const noexcept { return storageFormat_; }
      INT16 nextVolId () const noexcept { return nextVolId_; }
      const std::string &volFullname () const noexcept { return volFullname_; }
      const std::string &nextVolFullname () const noexcept { return nextVolFullname_; }
      bool hasOosStorageFormat () const noexcept { return storageFormat_ >= 1; }
      bool isSystemSector (DKNSECTS sect) const noexcept
      {
	return static_cast<long> (sect) * kSectNPages <= static_cast<long> (sysLastPage_);
      }
      long tdePages () const noexcept { return tdePages_.load (std::memory_order_relaxed); }

      bool isPageAllocated (long pageid) const noexcept;
      bool isTempPurpose () const noexcept { return !purposeUnknown_ && purpose_ == DB_TEMPORARY_DATA_PURPOSE; }
      bool isPurposeUnknown () const noexcept { return purposeUnknown_; }
      bool isListedInVinf () const noexcept { return listedInVinf_; }
      void setListedInVinf (bool v) noexcept { listedInVinf_ = v; }
      bool isRuntimeTempFile () const noexcept;
      bool isUnsupportedVersion () const noexcept { return unsupportedVersion_; }
      bool stabOutOfRange () const noexcept { return stabOutOfRange_; }
      const std::string &detectedVersion () const noexcept { return detectedVersion_; }
      const std::string &appliedSpec () const noexcept { return appliedSpec_; }

      /* Read-side arrays (used by UI / reporters / analyzers). */
      const SectorBuffers &read () const noexcept { return read_; }
      SectorBuffers &readMut () noexcept { return read_; }

      /* Write-side arrays (used by FileDiscovery & refresh). */
      SectorBuffers &write () noexcept { return *write_; }
      const SectorBuffers &write () const noexcept { return *write_; }

      ResidencyData &residency () noexcept { return residency_; }
      const ResidencyData &residency () const noexcept { return residency_; }

      VolumeBufmapData &bufmap () noexcept { return bufmap_; }
      const VolumeBufmapData &bufmap () const noexcept { return bufmap_; }

      DeepScanStats &deep () noexcept { return deep_; }
      const DeepScanStats &deep () const noexcept { return deep_; }

    private:
      std::string path_;
      FdCache &fdCache_;
      std::atomic<int> fd_{-1};
      uint64_t instanceId_ = 0;
      unsigned residencyGen_ = 0;

      INT16 volid_ = 0;
      INT16 iopagesize_ = 0;
      int userSize_ = 0;
      DKNSECTS nsectTotal_ = 0;
      DKNPAGES stabNPages_ = 0;
      PAGEID stabFirst_ = 0;
      DKNSECTS writeNsectTotal_ = 0;
      DKNPAGES writeStabNPages_ = 0;
      PAGEID writeStabFirst_ = 0;
      PAGEID sysLastPage_ = 0;
      PAGEID hwmPage_ = -1;
      DB_VOLPURPOSE purpose_ = DB_PERMANENT_DATA_PURPOSE;
      INT32 storageFormat_ = 0;
      INT16 nextVolId_ = -1;
      std::string volFullname_;
      std::string nextVolFullname_;
      dev_t inodeDev_ = 0;
      ino_t inodeNum_ = 0;
      bool listedInVinf_ = false;
      bool refreshSkipped_ = false;
      bool fdPinOverflowRecorded_ = false;
      bool unsupportedVersion_ = false;
      bool stabOutOfRange_ = false;
      bool purposeUnknown_ = false;
      std::string detectedVersion_;
      std::string appliedSpec_;

      std::atomic<long> tdePages_{0};
      std::vector<uint64_t> tdeBm_;

      SectorBuffers read_;
      SectorBuffers shadow_;
      SectorBuffers *write_ = &read_;

      ResidencyData residency_;
      VolumeBufmapData bufmap_;
      DeepScanStats deep_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_VOLUME_HPP_
