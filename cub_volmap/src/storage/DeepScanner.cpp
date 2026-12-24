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
#include "monitor/DiskIoMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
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

  void DeepScanner::returnColdCache (Volume &vol, const unsigned char *prevec, size_t o0, size_t o1, bool count)
  {
    if (prevec == nullptr)
      {
	return;
      }
    const size_t osPg = osPageSize ();
    size_t r0 = static_cast<size_t> (-1);
    for (size_t o = o0; o <= o1; o++)
      {
	const bool cold = (o < o1) && ((prevec[o] & 1) == 0);
	if (cold && r0 == static_cast<size_t> (-1))
	  {
	    r0 = o;
	  }
	else if (!cold && r0 != static_cast<size_t> (-1))
	  {
	    (void) posix_fadvise (vol.fd (), static_cast<off_t> (r0 * osPg),
				  static_cast<off_t> ((o - r0) * osPg), POSIX_FADV_DONTNEED);
	    if (count)
	      {
		vol.deep ().cacheReturned += static_cast<int64_t> ((o - r0) * osPg);
	      }
	    r0 = static_cast<size_t> (-1);
	  }
	if (count && o < o1 && ((prevec[o] & 1) != 0))
	  {
	    vol.deep ().cacheKept += static_cast<int64_t> (osPg);
	  }
      }
  }

  void DeepScanner::scan (VolumeRepository &vols, const VolIdFilter &filter)
  {
    const int prv = userAreaOffset ();
    const size_t osPg = osPageSize ();
    for (int vi = 0; vi < vols.count (); vi++)
      {
	Volume &vol = vols.at (vi);
	if (!filter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	const size_t sectBytes = static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
	const size_t osPerSect = (sectBytes + osPg - 1) / osPg;
	const size_t maplen = static_cast<size_t> (vol.nSectTotal ()) * sectBytes;
	const size_t preOsPages = (maplen + osPg - 1) / osPg;
	const size_t raOsPages = readAheadOsPages (vol.path ().c_str ());

	std::vector<unsigned char> prevec;
	int snapErr = 0;
	if (maplen > 0)
	  {
	    const int mapFd = vol.fd ();
	    if (mapFd < 0)
	      {
		snapErr = errno ? errno : EIO;
	      }
	    else
	      {
		MmapGuard mg{mmap (nullptr, maplen, PROT_READ, MAP_SHARED, mapFd, 0), maplen};
		if (mg.ptr == MAP_FAILED)
		  {
		    snapErr = errno ? errno : EIO;
		  }
		else
		  {
		    try
		      {
			prevec.resize (preOsPages);
		      }
		    catch (const std::bad_alloc &)
		      {
			snapErr = ENOMEM;
			prevec.clear ();
		      }
		    if (snapErr == 0 && mincore (mg.ptr, maplen, prevec.data ()) != 0)
		      {
			snapErr = errno ? errno : EIO;
			prevec.clear ();
		      }
		  }
	      }
	  }
	const unsigned char *prePtr = prevec.empty () ? nullptr : prevec.data ();
	if (maplen > 0 && prePtr == nullptr)
	  {
	    std::fprintf (stderr,
			  "volmap: --deep: %s: cannot snapshot OS page cache (%s) - skipping volume to avoid polluting"
			  " page cache\n",
			  vol.path ().c_str (), std::strerror (snapErr ? snapErr : EIO));
	    continue;
	  }

	std::vector<char> sectbuf (sectBytes);

	const auto &r = vol.read ();
	auto &ds = vol.deep ();
	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    if (!r.stab[static_cast<size_t> (s)])
	      {
		continue;
	      }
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
	    const size_t o1 = static_cast<size_t> (s + 1) * osPerSect;
	    const size_t o2 = (o1 + raOsPages < preOsPages) ? (o1 + raOsPages) : preOsPages;
	    returnColdCache (vol, prePtr, static_cast<size_t> (s) * osPerSect, o1, true);
	    if (s + 1 >= vol.nSectTotal () || !r.stab[static_cast<size_t> (s + 1)])
	      {
		returnColdCache (vol, prePtr, o1, o2, false);
	      }
	  }
      }
  }
} // namespace cub_volmap
