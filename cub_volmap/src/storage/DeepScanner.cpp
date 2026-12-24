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

#include "storage/DeepScanner.hpp"
#include "core/IoThrottle.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <new>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace cub_volmap
{
  namespace
  {
    size_t osPageSize () noexcept
    {
      const long p = sysconf (_SC_PAGESIZE);
      return (p > 0) ? static_cast<size_t> (p) : 4096;
    }

    struct MmapGuard
    {
      void *ptr = MAP_FAILED;
      size_t len = 0;
      ~MmapGuard ()
      {
	if (ptr != MAP_FAILED)
	  {
	    munmap (ptr, len);
	  }
      }
    };
  } // namespace
  bool DeepScanner::verifyMincoreTrust (VolumeRepository &vols, const VolIdFilter &filter)
  {
    for (int vi = 0; vi < vols.count (); vi++)
      {
	Volume &vol = vols.at (vi);
	if (filter.isSelected (vol.volId ()) && !vol.mincoreTrusted ())
	  {
	    std::fprintf (stderr,
			  "volmap: --deep refused: %s is neither owned nor writable by this user, so mincore(2)"
			  " cannot tell which pages the server had cached and the scan could not give back the cache it"
			  " uses - run as the database owner\n",
			  vol.path ().c_str ());
	    return false;
	  }
      }
    return true;
  }

  size_t DeepScanner::readAheadOsPages (const char *volPath)
  {
    const size_t osPg = osPageSize ();
    size_t raOsPages = (4 * 1024 * 1024 + osPg - 1) / osPg;
    int maj = -1, min = -1;
    if (DiskIoMonitor::resolveBlockDevice (volPath, maj, min))
      {
	char sys[256];
	std::snprintf (sys, sizeof (sys), "/sys/dev/block/%d:%d/queue/read_ahead_kb", maj, min);
	FILE *f = std::fopen (sys, "r");
	if (f == nullptr)
	  {
	    std::snprintf (sys, sizeof (sys), "/sys/dev/block/%d:%d/../queue/read_ahead_kb", maj, min);
	    f = std::fopen (sys, "r");
	  }
	if (f != nullptr)
	  {
	    long kb = 0;
	    if (std::fscanf (f, "%ld", &kb) == 1 && kb >= 0)
	      {
		raOsPages = (static_cast<size_t> (kb) * 1024 + osPg - 1) / osPg;
	      }
	    std::fclose (f);
	  }
      }
    return raOsPages;
  }

  void DeepScanner::returnColdCache (int vfd, Volume &vol, const unsigned char *vec, size_t vecBaseOsPg, size_t o0,
				     size_t o1, bool count)
  {
    if (vec == nullptr || o1 <= o0 || vfd < 0)
      {
	return;
      }
    const size_t osPg = osPageSize ();
    size_t r0 = static_cast<size_t> (-1);
    for (size_t o = o0; o <= o1; o++)
      {
	const bool cold = (o < o1) && ((vec[o - vecBaseOsPg] & 1) == 0);
	if (cold && r0 == static_cast<size_t> (-1))
	  {
	    r0 = o;
	  }
	else if (!cold && r0 != static_cast<size_t> (-1))
	  {
	    (void) posix_fadvise (vfd, static_cast<off_t> (r0 * osPg),
				  static_cast<off_t> ((o - r0) * osPg), POSIX_FADV_DONTNEED);
	    if (count)
	      {
		vol.deep ().cacheReturned += static_cast<int64_t> ((o - r0) * osPg);
	      }
	    r0 = static_cast<size_t> (-1);
	  }
	if (count && o < o1 && ((vec[o - vecBaseOsPg] & 1) != 0))
	  {
	    vol.deep ().cacheKept += static_cast<int64_t> (osPg);
	  }
      }
  }

  bool DeepScanner::scan (VolumeRepository &vols, const VolIdFilter &filter, int ioLimitMbS, DiskIoMonitor *io,
			  pid_t serverPid, const std::atomic<bool> *stopFlag)
  {
    static constexpr size_t kDeepMapChunkBytes = 256ULL * 1024ULL * 1024ULL;
    const int prv = userAreaOffset ();
    const size_t osPg = osPageSize ();
    const int baseRate = (ioLimitMbS > 0) ? ioLimitMbS : 0;
    const int busyRate = (baseRate > 0) ? std::max (5, baseRate / 4) : 0;
    IoThrottle throttle (baseRate);
    struct timespec lastSample{};
    clock_gettime (CLOCK_MONOTONIC, &lastSample);
    bool stopped = false;

    for (int vi = 0; vi < vols.count () && !stopped; vi++)
      {
	Volume &vol = vols.at (vi);
	if (!filter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	const size_t sectBytes = static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
	const size_t osPerSect = (sectBytes + osPg - 1) / osPg;
	const size_t maplen = static_cast<size_t> (vol.nSectTotal ()) * sectBytes;
	const size_t totalOsPages = (maplen + osPg - 1) / osPg;
	const size_t raOsPages = readAheadOsPages (vol.path ().c_str ());

	if (maplen == 0)
	  {
	    continue;
	  }
	int localFd = -1;
	const int cachedFd = vol.isTempPurpose () ? -1 : vol.fd ();
	int mapFd = cachedFd;
	if (mapFd < 0)
	  {
	    localFd = open (vol.path ().c_str (), O_RDONLY | O_CLOEXEC);
	    mapFd = localFd;
	  }
	struct LocalFdGuard
	{
	  int fd = -1;
	  ~LocalFdGuard () { if (fd >= 0) close (fd); }
	} localFdGuard{localFd};
	if (mapFd < 0)
	  {
	    const int snapErr = errno ? errno : EIO;
	    std::fprintf (stderr,
			  "volmap: --deep: %s: cannot snapshot OS page cache (%s) - skipping volume to avoid polluting"
			  " page cache\n",
			  vol.path ().c_str (), std::strerror (snapErr));
	    continue;
	  }

	/* Keep mmap bounded to 256MB windows and re-sample mincore immediately before each sector
	 * read so pages warmed by the server during a long scan are never evicted via DONTNEED. */
	MmapGuard mg;
	size_t winStartByte = 0;
	size_t winLenByte = 0;
	std::vector<unsigned char> sectVec;
	std::vector<char> sectbuf (sectBytes);
	bool snapChecked = false;
	bool skipVol = false;

	auto ensureWindow = [&] (size_t startByte, size_t endByte, int &errOut) -> bool {
	  errOut = 0;
	  if (mg.ptr != MAP_FAILED && startByte >= winStartByte && endByte <= winStartByte + winLenByte)
	    {
	      return true;
	    }
	  if (mg.ptr != MAP_FAILED)
	    {
	      munmap (mg.ptr, mg.len);
	      mg.ptr = MAP_FAILED;
	      mg.len = 0;
	    }
	  const size_t alignedStart = (startByte / osPg) * osPg;
	  size_t needLen = (endByte > alignedStart) ? (endByte - alignedStart) : osPg;
	  size_t chunkLen = (kDeepMapChunkBytes > needLen) ? kDeepMapChunkBytes : needLen;
	  if (alignedStart >= maplen)
	    {
	      errOut = EINVAL;
	      return false;
	    }
	  if (chunkLen > maplen - alignedStart)
	    {
	      chunkLen = maplen - alignedStart;
	    }
	  void *p = mmap (nullptr, chunkLen, PROT_READ, MAP_SHARED, mapFd, static_cast<off_t> (alignedStart));
	  if (p == MAP_FAILED)
	    {
	      errOut = errno ? errno : EIO;
	      return false;
	    }
	  mg.ptr = p;
	  mg.len = chunkLen;
	  winStartByte = alignedStart;
	  winLenByte = chunkLen;
	  return true;
	};

	const auto &r = vol.read ();
	auto &ds = vol.deep ();
	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    if (stopFlag != nullptr && stopFlag->load (std::memory_order_relaxed))
	      {
		stopped = true;
		break;
	      }
	    if (!r.stab[static_cast<size_t> (s)])
	      {
		continue;
	      }
	    if (io != nullptr)
	      {
		struct timespec now{};
		clock_gettime (CLOCK_MONOTONIC, &now);
		const long dtMs = (now.tv_sec - lastSample.tv_sec) * 1000L
				  + (now.tv_nsec - lastSample.tv_nsec) / 1000000L;
		if (dtMs >= 500L)
		  {
		    io->sample (serverPid);
		    lastSample = now;
		    if (baseRate > 0)
		      {
			throttle.setRateMbS (io->isBusy () ? busyRate : baseRate);
		      }
		  }
	      }
	    if (baseRate > 0 && !throttle.consume (sectBytes, stopFlag))
	      {
		stopped = true;
		break;
	      }
	    const size_t o0 = static_cast<size_t> (s) * osPerSect;
	    const size_t o1 = std::min (o0 + osPerSect, totalOsPages);
	    const size_t o2 = std::min (o1 + raOsPages, totalOsPages);
	    const size_t spanOs = (o2 > o0) ? (o2 - o0) : 0;
	    const size_t byteStart = o0 * osPg;
	    const size_t byteEnd = std::min (o2 * osPg, maplen);
	    int snapErr = 0;
	    bool haveSnap = false;
	    if (spanOs > 0 && ensureWindow (byteStart, byteEnd, snapErr))
	      {
		try
		  {
		    sectVec.resize (spanOs);
		    void *basePtr = static_cast<char *> (mg.ptr) + (byteStart - winStartByte);
		    const size_t mapSpan = (byteEnd > byteStart) ? (byteEnd - byteStart) : 0;
		    if (mapSpan > 0 && mincore (basePtr, mapSpan, sectVec.data ()) == 0)
		      {
			haveSnap = true;
		      }
		    else
		      {
			snapErr = errno ? errno : EIO;
		      }
		  }
		catch (const std::bad_alloc &)
		  {
		    snapErr = ENOMEM;
		  }
	      }
	    if (!haveSnap)
	      {
		if (!snapChecked)
		  {
		    std::fprintf (stderr,
				  "volmap: --deep: %s: cannot snapshot OS page cache (%s) - skipping volume to avoid"
				  " polluting page cache\n",
				  vol.path ().c_str (), std::strerror (snapErr ? snapErr : EIO));
		    skipVol = true;
		    break;
		  }
		continue;
	      }
	    snapChecked = true;

	    if (vol.readRaw (sectbuf.data (), sectBytes, static_cast<off_t> (s) * static_cast<off_t> (sectBytes))
		!= static_cast<ssize_t> (sectBytes))
	      {
		continue;
	      }
	    for (int pg = 0; pg < kSectNPages; pg++)
	      {
		const char *iopage = sectbuf.data () + static_cast<size_t> (pg) * static_cast<size_t> (vol.ioPageSize ());
		const auto *p = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
		const long lp = static_cast<long> (s) * kSectNPages + pg;
		if (lp > INT32_MAX)
		  {
		    continue;
		  }
		const PAGEID pageid = static_cast<PAGEID> (lp);

		if (((r.pagebm[static_cast<size_t> (s)] >> pg) & 1) == 0)
		  {
		    continue;
		  }
		if (p->pageid != pageid || p->volid != vol.volId ())
		  {
		    continue;
		  }
		if ((p->pflag & 0x3) != 0)
		  {
		    ds.tdeSkipped++;
		    continue;
		  }
		if (isSlottedDataPage (p->ptype))
		  {
		    const auto *sphdr = reinterpret_cast<const SPAGE_HEADER *> (iopage + prv);
		    if (sphdr->num_slots >= 0 && sphdr->num_slots <= vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT))
			&& sphdr->num_records >= 0 && sphdr->num_records <= sphdr->num_slots
			&& sphdr->total_free >= 0 && sphdr->total_free <= vol.userSize ())
		      {
			ds.dataPages++;
			ds.freeBytes += sphdr->total_free;
			ds.recs += sphdr->num_records;
			for (int slotid = 0; slotid < sphdr->num_slots; slotid++)
			  {
			    const auto *slot = reinterpret_cast<const SPAGE_SLOT *> (iopage + prv + vol.userSize ()
										     - sizeof (SPAGE_SLOT))
					       - slotid;
			    ds.slots++;
			    if (slot->record_type == REC_RELOCATION || slot->record_type == REC_NEWHOME)
			      {
				ds.fwdSlots++;
			      }
			  }
		      }
		    else
		      {
			ds.corruptPages++;
		      }
		  }
	      }
	    returnColdCache (mapFd, vol, sectVec.data (), o0, o0, o1, true);
	    if (s + 1 >= vol.nSectTotal () || !r.stab[static_cast<size_t> (s + 1)])
	      {
		returnColdCache (mapFd, vol, sectVec.data (), o0, o1, o2, false);
	      }
	  }
	(void) skipVol;
      }
    return !stopped;
  }
} // namespace cub_volmap
