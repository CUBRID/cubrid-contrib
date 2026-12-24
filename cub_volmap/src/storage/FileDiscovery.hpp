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

#ifndef CUB_VOLMAP_STORAGE_FILE_DISCOVERY_HPP_
#define CUB_VOLMAP_STORAGE_FILE_DISCOVERY_HPP_

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/DatabaseConfig.hpp"
#include "core/IoThrottle.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

namespace cub_volmap
{
  /* Discovers files via the engine's File Tracker + sector probing,
   * supports progressive background slicing (-i) and incremental LSA-cached refresh. */
  class FileDiscovery
  {
    public:
      FileDiscovery (VolumeRepository &vols, FileRegistry &files, bool noTracker, bool fullSweep);

      /* Batch mode: complete discovery (tracker -> pass A -> pass B). */
      bool discoverAll ();

      /* Interactive mode: initialize progressive state without blocking the first frame. */
      void beginProgressive ();

      /* Perform one bounded scan slice (runs tracker lazily on first slice, then probes).
       * Returns true when the entire progressive scan is complete. */
      bool stepProgressive (long budget, bool userIdle, bool workerThreadsActive, bool ioBusy = false,
			    IoThrottle *throttle = nullptr);
      void publishScanSlice () noexcept { scanSliceGen_.fetch_add (1, std::memory_order_release); }
      void finishScan () noexcept
      {
	captureRefreshSnap ();
	scanActive_.store (false, std::memory_order_release);
	scanSliceGen_.fetch_add (1, std::memory_order_release);
      }
      void abortScan () noexcept;

      /* Incremental refresh: re-read stabs, re-apply unchanged LSA sector caches,
       * re-walk moved headers & tracker, delta-probe unowned sectors. */
      bool refresh (bool *ioErrOut = nullptr, const std::atomic<bool> *stopFlag = nullptr);
      void setStopFlag (const std::atomic<bool> *flag) noexcept { stopFlag_ = flag; }
      bool isStopped () const noexcept { return stopFlag_ != nullptr && stopFlag_->load (std::memory_order_relaxed); }

      /* Status accessors. */
      int trackerState () const noexcept { return trackerState_.load (std::memory_order_acquire); } // 0 not tried, 1 read, -1 unreadable
      bool noTracker () const noexcept { return noTracker_; }
      const std::string &trackerWhy () const noexcept { return trackerWhy_; }
      int filesTracked () const noexcept { return filesTracked_.load (std::memory_order_relaxed); }
      long probeSectors () const noexcept { return probeSectors_.load (std::memory_order_relaxed); }
      long sweepLeft () const noexcept { return sweepLeft_.load (std::memory_order_relaxed); }
      long dupSectorClaims () const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	return dupSectorClaims_;
      }
      INT16 firstDupVol () const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	return firstDupVol_;
      }
      DKNSECTS firstDupSect () const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	return firstDupSect_;
      }
      void dupSectorSnapshot (long &claimsOut, INT16 &volOut, DKNSECTS &sectOut) const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	claimsOut = dupSectorClaims_;
	volOut = firstDupVol_;
	sectOut = firstDupSect_;
      }
      INT16 lastRefreshIoFailVol () const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	return lastIoFailVolId_;
      }
      int lastRefreshIoFailErrno () const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	return lastIoFailErrno_;
      }
      bool lastRefreshIoFail (INT16 &volOut, int &errnoOut) const
      {
	std::lock_guard<std::mutex> lk (diagMx_);
	volOut = lastIoFailVolId_;
	errnoOut = lastIoFailErrno_;
	return volOut >= 0;
      }

      bool isScanActive () const noexcept { return scanActive_.load (std::memory_order_acquire); }
      int64_t scanProbed () const noexcept { return scanProbed_.load (std::memory_order_relaxed); }
      int64_t scanTotal () const noexcept { return scanTotal_.load (std::memory_order_relaxed); }
      unsigned scanSliceGen () const noexcept { return scanSliceGen_.load (std::memory_order_acquire); }
      void setPreferredVolume (int vi) noexcept { scanPref_.store (vi, std::memory_order_relaxed); }
      void syncVolumeList ();

      /* Last incremental refresh statistics (used by VOLMAP_REFRESH_LOOPS verification hook). */
      long lastRefreshCached () const noexcept { return rfCached_; }
      long lastRefreshWalked () const noexcept { return rfWalked_; }
      bool lastRefreshTrackerWalked () const noexcept { return rfTrackerWalked_; }

      FileRegistry &files () noexcept { return files_; }
      void invalidateTrackerCache () noexcept
      {
	trkPages_.clear ();
	trkLsa_.clear ();
      }
      void resetTrackerState () noexcept
      {
	trackerState_.store (0, std::memory_order_release);
	trackerWhy_.clear ();
      }

    private:
      struct TrackItem
      {
	INT32 fileid;
	INT16 volid;
	INT16 type;
	unsigned char isMarkedDeleted;
	unsigned char pad[7];
      };
      static_assert (sizeof (TrackItem) == 16, "TrackItem must match 16-byte on-disk FILE_TRACK_ITEM");

      bool readFileHeader (Volume *vol, PAGEID pageid, int wantType, char *iopage);
      bool walkExtdata (Volume &vol, const char *iopage, int offset, bool isPartial, int fileIdx,
			bool skipPreserved = false);
      int tryFileHeader (Volume &vol, PAGEID pageid, const char *iopage);
      void probeSector (Volume &vol, DKNSECTS sect, char *iopage, int npages, IoThrottle *throttle = nullptr);

      bool locateTracker (VPID &firstOut, std::string &whyOut);
      int walkTracker (const VPID &first, std::string &whyOut);
      void discoverTracker ();
      void sampleTde (Volume &vol);
      long countUnownedSectors () const noexcept;
      bool discoverFromPass (int firstPass);
      int scanOrder (int oi) const noexcept;
      void recordDupSector (INT16 volid, DKNSECTS sect) noexcept;
      void publishDupStats ();
      void publishIoFail (INT16 volid, int err);
      struct VolStatSig
      {
	INT16 volid = -1;
	uint64_t instanceId = 0;
	DKNSECTS nSectTotal = 0;
	int64_t size = 0;
	int64_t mtimeSec = 0;
	int64_t mtimeNsec = 0;

	bool operator== (const VolStatSig &o) const noexcept
	{
	  return volid == o.volid && instanceId == o.instanceId && nSectTotal == o.nSectTotal
		 && size == o.size && mtimeSec == o.mtimeSec && mtimeNsec == o.mtimeNsec;
	}
      };
      bool captureVolSigs (std::vector<VolStatSig> &out, bool &hasTempOut) const;
      std::string resolveLgatPath () const;
      void captureRefreshSnap (bool hadSkipped = false);
      bool tryGlobalRefreshShortCircuit ();

      VolumeRepository &vols_;
      FileRegistry &files_;
      bool noTracker_ = false;
      bool fullSweep_ = false;

      std::atomic<int> trackerState_{0};
      std::string trackerWhy_;
      VPID trackerFirst_{-1, -1};
      std::atomic<int> filesTracked_{0};
      std::atomic<long> probeSectors_{0};
      std::atomic<long> sweepLeft_{0};

      /* Tracker LSA cache for incremental refresh. */
      std::vector<VPID> trkPages_;
      std::vector<uint64_t> trkLsa_;
      unsigned trkGen_ = 0;

      /* Progressive scan state. */
      std::atomic<bool> scanActive_{false};
      bool trackerDoneInProgressive_ = false;
      bool pass1Active_ = false;
      struct ScanCursor
      {
	uint64_t volInstanceId = 0;
	DKNSECTS pos = 0;
      };
      std::unordered_map<INT16, ScanCursor> scanPosByVol_;
      std::unordered_map<INT16, ScanCursor> pass1PosByVol_;
      std::atomic<int64_t> scanProbed_{0};
      std::atomic<int64_t> scanTotal_{0};
      std::atomic<unsigned> scanSliceGen_{0};
      std::atomic<int> scanPref_{0};

      /* Incremental refresh stats. */
      long rfCached_ = 0;
      long rfWalked_ = 0;
      bool rfTrackerWalked_ = false;
      unsigned rfEpoch_ = 0;

      /* Cooperative cancellation & integrity stats. */
      const std::atomic<bool> *stopFlag_ = nullptr;
      mutable std::mutex diagMx_;
      long dupSectorClaims_ = 0;
      INT16 firstDupVol_ = -1;
      DKNSECTS firstDupSect_ = -1;
      INT16 lastIoFailVolId_ = -1;
      int lastIoFailErrno_ = 0;
      long writeDupSectorClaims_ = 0;
      INT16 writeFirstDupVol_ = -1;
      DKNSECTS writeFirstDupSect_ = -1;

      /* Global refresh short-circuit snapshot (_lgat LSA + volume stat signatures). */
      bool hasPrevRefreshSnap_ = false;
      bool prevHadSkipped_ = false;
      ActiveLogLsaSnapshot prevLogLsa_;
      std::vector<VolStatSig> prevVolSig_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_FILE_DISCOVERY_HPP_
