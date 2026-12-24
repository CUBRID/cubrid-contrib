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

#include "storage/FileDiscovery.hpp"
#include "core/FormatUtil.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>
#include <unordered_set>

namespace cub_volmap
{
  namespace
  {
    size_t osPageSz () noexcept
    {
      const long p = sysconf (_SC_PAGESIZE);
      return (p > 0) ? static_cast<size_t> (p) : 4096;
    }

    struct ColdRangeSnap
    {
      size_t alignedOff = 0;
      std::vector<unsigned char> vec;
    };

    bool snapshotColdPages (int fd, off_t off, size_t len, ColdRangeSnap &out)
    {
      out.alignedOff = 0;
      out.vec.clear ();
      if (fd < 0 || off < 0 || len == 0)
	{
	  return false;
	}
      const size_t osPg = osPageSz ();
      const size_t start = static_cast<size_t> (off);
      const size_t alignedOff = (start / osPg) * osPg;
      const size_t alignedEnd = ((start + len + osPg - 1) / osPg) * osPg;
      const size_t alignedLen = (alignedEnd > alignedOff) ? (alignedEnd - alignedOff) : osPg;
      void *ptr = mmap (nullptr, alignedLen, PROT_READ, MAP_SHARED, fd, static_cast<off_t> (alignedOff));
      if (ptr == MAP_FAILED)
	{
	  return false;
	}
      const size_t nOsPg = alignedLen / osPg;
      out.vec.resize (nOsPg);
      const bool ok = (mincore (ptr, alignedLen, out.vec.data ()) == 0);
      munmap (ptr, alignedLen);
      if (!ok)
	{
	  out.vec.clear ();
	  return false;
	}
      out.alignedOff = alignedOff;
      return true;
    }

    void returnColdPages (int fd, const ColdRangeSnap &snap)
    {
      if (fd < 0 || snap.vec.empty ())
	{
	  return;
	}
      const size_t osPg = osPageSz ();
      const size_t n = snap.vec.size ();
      size_t r0 = static_cast<size_t> (-1);
      for (size_t i = 0; i <= n; i++)
	{
	  const bool cold = (i < n) && ((snap.vec[i] & 1) == 0);
	  if (cold && r0 == static_cast<size_t> (-1))
	    {
	      r0 = i;
	    }
	  else if (!cold && r0 != static_cast<size_t> (-1))
	    {
	      (void) posix_fadvise (fd, static_cast<off_t> (snap.alignedOff + r0 * osPg),
				    static_cast<off_t> ((i - r0) * osPg), POSIX_FADV_DONTNEED);
	      r0 = static_cast<size_t> (-1);
	    }
	}
    }
  } // namespace

  FileDiscovery::FileDiscovery (VolumeRepository &vols, FileRegistry &files, bool noTracker, bool fullSweep)
    : vols_ (vols), files_ (files), noTracker_ (noTracker), fullSweep_ (fullSweep)
  {
  }

  void FileDiscovery::recordDupSector (INT16 volid, DKNSECTS sect) noexcept
  {
    if (writeDupSectorClaims_ == 0)
      {
	writeFirstDupVol_ = volid;
	writeFirstDupSect_ = sect;
      }
    writeDupSectorClaims_++;
  }

  void FileDiscovery::publishDupStats ()
  {
    std::lock_guard<std::mutex> lk (diagMx_);
    firstDupVol_ = writeFirstDupVol_;
    firstDupSect_ = writeFirstDupSect_;
    dupSectorClaims_ = writeDupSectorClaims_;
  }

  void FileDiscovery::publishIoFail (INT16 volid, int err)
  {
    std::lock_guard<std::mutex> lk (diagMx_);
    lastIoFailVolId_ = volid;
    lastIoFailErrno_ = err;
  }

  bool FileDiscovery::readFileHeader (Volume *vol, PAGEID pageid, int wantType, char *iopage)
  {
    const long writePages = (vol != nullptr) ? static_cast<long> (vol->writeNSectTotal ()) * kSectNPages : 0;
    if (vol == nullptr || pageid <= vol->sysLastPage () || static_cast<long> (pageid) >= writePages
	|| !vol->readIoPage (pageid, iopage))
      {
	return false;
      }
    const auto *fhead = reinterpret_cast<const FILE_HEADER *> (iopage + userAreaOffset ());
    if (fhead->self.fileid != pageid || fhead->self.volid != vol->volId ())
      {
	return false;
      }
    const INT32 rawType = readRawFileType (*fhead);
    if (rawType < static_cast<INT32> (FILE_TRACKER) || rawType >= static_cast<INT32> (FILE_LAST)
	|| fhead->n_sector_total <= 0)
      {
	return false;
      }
    return (wantType == FILE_LAST || rawType == static_cast<INT32> (wantType));
  }

  /* Returns true ONLY when the entire extdata chain completed cleanly to VPID_ISNULL
   * without encountering a missing, refresh-skipped, or out-of-range volume/sector.
   * Returning false lets callers invalidate hdrLsa so partial tables are never cached
   * across volume arrival, recovery, or live extension. */
  bool FileDiscovery::walkExtdata (Volume &vol, const char *iopage, int offset, bool isPartial, int fileIdx,
				   bool skipPreserved)
  {
    const int prv = userAreaOffset ();
    std::vector<char> cur (static_cast<size_t> (vols_.maxIoPageSize ()));
    Volume *curVol = &vol;
    std::memcpy (cur.data (), iopage, static_cast<size_t> (vol.ioPageSize ()));

    std::unordered_set<uint64_t> seen;
    auto vpidKey = [] (INT16 vid, PAGEID pid) noexcept -> uint64_t {
      return (static_cast<uint64_t> (static_cast<uint16_t> (vid)) << 32)
	     | static_cast<uint64_t> (static_cast<uint32_t> (pid));
    };
    PAGEID curPageId = files_.writeAt (fileIdx).vfid.fileid;
    bool sawSkippedVol = false;

    for (int guard = 0; guard < 1000000; guard++)
      {
	if (!seen.insert (vpidKey (curVol->volId (), curPageId)).second)
	  {
	    return false;
	  }
	const int expectedSize = isPartial ? static_cast<int> (sizeof (FILE_PARTIAL_SECTOR))
					   : static_cast<int> (sizeof (VSID));
	const int userLim = prv + curVol->userSize ();
	if (offset < 0 || prv + offset + static_cast<int> (sizeof (FILE_EXTENSIBLE_DATA)) > userLim)
	  {
	    return false;
	  }
	const auto *extdata = reinterpret_cast<const FILE_EXTENSIBLE_DATA *> (cur.data () + prv + offset);
	const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
	const char *items = reinterpret_cast<const char *> (extdata) + alignedHdr;
	if (extdata->size_of_item != expectedSize || extdata->n_items < 0
	    || prv + offset + alignedHdr + static_cast<int64_t> (extdata->n_items) * expectedSize > userLim)
	  {
	    return false;
	  }

	FileEntry &f = files_.writeAt (fileIdx);
	for (int i = 0; i < extdata->n_items; i++)
	  {
	    VSID vsid;
	    uint64_t bitmap = ~static_cast<uint64_t> (0);
	    int npages = kSectNPages;
	    if (isPartial)
	      {
		FILE_PARTIAL_SECTOR partsect;
		std::memcpy (&partsect, items + i * expectedSize, sizeof (partsect));
		vsid = partsect.vsid;
		bitmap = partsect.page_bitmap;
		npages = __builtin_popcountll (bitmap);
	      }
	    else
	      {
		std::memcpy (&vsid, items + i * expectedSize, sizeof (vsid));
	      }

	    Volume *sv = vols_.findByVolId (vsid.volid);
	    if (sv != nullptr && sv->refreshSkipped ())
	      {
		sawSkippedVol = true;
		if (!skipPreserved && vsid.sectid >= 0 && vsid.sectid < sv->writeNSectTotal ())
		  {
		    const auto &w = sv->write ();
		    const size_t sid = static_cast<size_t> (vsid.sectid);
		    if (w.owner[sid] == fileIdx)
		      {
			f.sectorsSeen++;
			f.allocPages += w.alloc[sid];
			f.sects.push_back (SectorRef{vsid.volid, vsid.sectid, w.pagebm[sid]});
		      }
		  }
		continue;
	      }
	    if (sv != nullptr && vsid.sectid >= 0 && vsid.sectid < sv->writeNSectTotal ())
	      {
		auto &w = sv->write ();
		const size_t sid = static_cast<size_t> (vsid.sectid);
		if (!w.stab[sid] || (w.owner[sid] >= 0 && w.owner[sid] != fileIdx))
		  {
		    if (w.stab[sid] && w.owner[sid] >= 0 && w.owner[sid] != fileIdx)
		      {
			recordDupSector (sv->volId (), vsid.sectid);
		      }
		    continue;
		  }
		if (w.owner[sid] != fileIdx)
		  {
		    w.pagebm[sid] = bitmap;
		    w.alloc[sid] = npages;
		    std::atomic_thread_fence (std::memory_order_release);
		    w.owner[sid] = fileIdx;
		    f.sectorsSeen++;
		    f.allocPages += npages;
		    f.sects.push_back (SectorRef{vsid.volid, vsid.sectid, bitmap});
		  }
		else
		  {
		    const int prevAlloc = w.alloc[sid];
		    w.pagebm[sid] |= bitmap;
		    const int nextAlloc = __builtin_popcountll (w.pagebm[sid]);
		    w.alloc[sid] = nextAlloc;
		    f.allocPages += (nextAlloc - prevAlloc);
		    for (auto &sr : f.sects)
		      {
			if (sr.volid == vsid.volid && sr.sectid == vsid.sectid)
			  {
			    sr.bitmap = w.pagebm[sid];
			    break;
			  }
		      }
		  }
	      }
	    else
	      {
		sawSkippedVol = true;
	      }
	  }

	const VPID next = extdata->vpid_next;
	if (VPID_ISNULL (&next))
	  {
	    return !sawSkippedVol;
	  }
	curVol = vols_.findByVolId (next.volid);
	if (curVol == nullptr || next.pageid < 0 || !curVol->readIoPage (next.pageid, cur.data ()))
	  {
	    return false;
	  }
	const auto *npr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (cur.data ());
	if (npr->ptype != PAGE_FTAB || npr->pageid != next.pageid || npr->volid != curVol->volId ()
	    || (npr->pflag & 0x3) != 0)
	  {
	    return false;
	  }
	curPageId = next.pageid;
	offset = 0;
      }
    return false;
  }

  int FileDiscovery::tryFileHeader (Volume &vol, PAGEID pageid, const char *iopage)
  {
    const auto *fhead = reinterpret_cast<const FILE_HEADER *> (iopage + userAreaOffset ());
    if (fhead->self.fileid != pageid || fhead->self.volid != vol.volId ())
      {
	return -1;
      }
    const INT32 rawType = readRawFileType (*fhead);
    if (rawType < static_cast<INT32> (FILE_TRACKER) || rawType >= static_cast<INT32> (FILE_LAST)
	|| fhead->n_page_total < 0 || fhead->n_sector_total <= 0)
      {
	return -1;
      }
    int idx = files_.writeFind (vol.volId (), pageid);
    if (idx < 0)
      {
	idx = files_.writeAdd (*fhead);
	if (idx < 0)
	  {
	    return -1;
	  }
      }
    else
      {
	files_.writeAt (idx).fillFromHeader (*fhead);
      }
    FileEntry &f = files_.writeAt (idx);
    f.sects.clear ();
    f.sectorsSeen = 0;
    f.allocPages = 0;
    f.refreshedGen = rfEpoch_;
    bool complete = true;
    if (fhead->offset_to_partial_ftab >= 0)
      {
	if (!walkExtdata (vol, iopage, fhead->offset_to_partial_ftab, true, idx))
	  {
	    complete = false;
	  }
      }
    if (fhead->offset_to_full_ftab >= 0)
      {
	if (!walkExtdata (vol, iopage, fhead->offset_to_full_ftab, false, idx))
	  {
	    complete = false;
	  }
      }
    f.hdrLsa = complete ? LsaUtil::headerLsaForCache (iopage) : 0;
    return idx;
  }

  void FileDiscovery::probeSector (Volume &vol, DKNSECTS s, char *iopage, int npages, IoThrottle *throttle)
  {
    for (int pg = 0; pg < npages; pg++)
      {
	if (throttle != nullptr && !throttle->consume (static_cast<size_t> (vol.ioPageSize ()), stopFlag_))
	  {
	    return;
	  }
	FILEIO_PAGE_RESERVED prvArea;
	const long lp = static_cast<long> (s) * kSectNPages + pg;
	if (lp > INT32_MAX)
	  {
	    return;
	  }
	const PAGEID pageid = static_cast<PAGEID> (lp);
	if (pageid <= vol.sysLastPage ())
	  {
	    continue;
	  }
	if (vol.readRaw (&prvArea, sizeof (prvArea), static_cast<off_t> (pageid) * vol.ioPageSize ())
	    != static_cast<ssize_t> (sizeof (prvArea)))
	  {
	    return;
	  }
	if ((prvArea.pflag & 0x3) != 0)
	  {
	    vol.recordTdePage (s, pg);
	  }
	if (prvArea.ptype != PAGE_FTAB || prvArea.pageid != pageid || prvArea.volid != vol.volId ())
	  {
	    continue;
	  }
	if (files_.writeFind (vol.volId (), pageid) < 0 && vol.readIoPage (pageid, iopage))
	  {
	    (void) tryFileHeader (vol, pageid, iopage);
	  }
      }
  }

  bool FileDiscovery::locateTracker (VPID &firstOut, std::string &whyOut)
  {
    Volume *vol0 = vols_.findByVolId (0);
    if (vol0 == nullptr)
      {
	whyOut = "volume 0 is not open";
	return false;
      }
    const int prv = userAreaOffset ();
    const size_t maxIo = static_cast<size_t> (vols_.maxIoPageSize ());
    std::vector<char> page (maxIo);
    std::vector<char> hpage (maxIo);
    if (!vol0->readIoPage (0, page.data ()))
      {
	whyOut = "volume 0 header could not be read";
	return false;
      }

    int shifts[2] = {0, -8};
    int nshift = 1;
    if (vols_.layout () == VolumeLayout::V114Plus)
      {
	shifts[0] = 0;
	nshift = 1;
      }
    else if (vols_.layout () == VolumeLayout::Unknown)
      {
	shifts[0] = 0;
	shifts[1] = -8;
	nshift = 2;
      }
    else
      {
	shifts[0] = -8;
	nshift = 1;
      }

    HFID hfid;
    int bootIdx = -1;
    for (int si = 0; si < nshift && bootIdx < 0; si++)
      {
	std::memcpy (&hfid, page.data () + prv + offsetof (DISK_VOLUME_HEADER, boot_hfid) + shifts[si], sizeof (hfid));
	if (hfid.vfid.volid != 0 || hfid.vfid.fileid <= 0 || hfid.hpgid <= 0)
	  {
	    continue;
	  }
	if (!readFileHeader (vol0, hfid.vfid.fileid, FILE_HEAP, hpage.data ()))
	  {
	    continue;
	  }
	bootIdx = files_.writeFind (0, hfid.vfid.fileid);
	if (bootIdx < 0 || files_.writeAt (bootIdx).sects.empty ())
	  {
	    const int ti = tryFileHeader (*vol0, hfid.vfid.fileid, hpage.data ());
	    if (bootIdx < 0)
	      {
		bootIdx = ti;
	      }
	  }
      }
    if (bootIdx < 0)
      {
	whyOut = "boot heap not found from the volume 0 header";
	return false;
      }

    const auto bootSects = files_.writeAt (bootIdx).sects;
    bool found = false;
    for (size_t si = 0; si < bootSects.size () && !found; si++)
      {
	const auto &sr = bootSects[si];
	Volume *svp = vols_.findByVolId (sr.volid);
	if (svp == nullptr || sr.sectid < 0 || sr.sectid >= svp->writeNSectTotal ())
	  {
	    continue;
	  }
	Volume &sv = *svp;
	const DKNSECTS s = sr.sectid;
	for (int pg = 0; pg < kSectNPages && !found; pg++)
	  {
	    const long lp = static_cast<long> (s) * kSectNPages + pg;
	    if (lp > INT32_MAX)
	      {
		break;
	      }
	    const PAGEID pageid = static_cast<PAGEID> (lp);
	    if (((sr.bitmap >> pg) & 1) == 0 || (&sv == vol0 && pageid == hfid.vfid.fileid)
		|| !sv.readIoPage (pageid, page.data ()))
	      {
		continue;
	      }
	    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (page.data ());
	    const auto *sph = reinterpret_cast<const SPAGE_HEADER *> (page.data () + prv);
	    if (pr->ptype != PAGE_HEAP || pr->pageid != pageid || pr->volid != sv.volId ()
		|| sph->num_slots <= 1 || sph->num_slots > sv.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
	      {
		continue;
	      }
	    for (int slotid = 1; slotid < sph->num_slots && !found; slotid++)
	      {
		const auto *slot = reinterpret_cast<const SPAGE_SLOT *> (page.data () + prv + sv.userSize ()
									 - sizeof (SPAGE_SLOT))
				   - slotid;
		if (slot->record_type != REC_HOME || slot->record_length < sizeof (VFID)
		    || slot->offset_to_record == 0
		    || slot->offset_to_record + sizeof (VFID) > static_cast<unsigned> (sv.userSize ()))
		  {
		    continue;
		  }
		VFID cand;
		std::memcpy (&cand, page.data () + prv + slot->offset_to_record, sizeof (cand));
		if (cand.volid != 0 || cand.fileid <= 0
		    || !readFileHeader (vol0, cand.fileid, FILE_TRACKER, hpage.data ()))
		  {
		    continue;
		  }
		firstOut = reinterpret_cast<const FILE_HEADER *> (hpage.data () + prv)->vpid_sticky_first;
		found = !VPID_ISNULL (&firstOut);
		if (found)
		  {
		    int ti = files_.writeFind (0, cand.fileid);
		    if (ti < 0)
		      {
			ti = tryFileHeader (*vol0, cand.fileid, hpage.data ());
		      }
		    if (ti >= 0)
		      {
			files_.writeAt (ti).tracked = 1;
			files_.setWriteTrackerSelfIndex (ti);
		      }
		  }
	      }
	  }
      }
    if (!found)
      {
	whyOut = "no record of the boot heap names a FILE_TRACKER header";
      }
    return found;
  }

  int FileDiscovery::walkTracker (const VPID &first, std::string &whyOut)
  {
    const int prv = userAreaOffset ();
    const size_t maxIo = static_cast<size_t> (vols_.maxIoPageSize ());
    std::vector<char> page (maxIo);
    std::vector<char> hpage (maxIo);

    rfTrackerWalked_ = false;
    if (!trkPages_.empty ())
      {
	bool same = true;
	for (size_t k = 0; k < trkPages_.size () && same; k++)
	  {
	    if (isStopped ())
	      {
		return -1;
	      }
	    Volume *vol = vols_.findByVolId (trkPages_[k].volid);
	    FILEIO_PAGE_RESERVED pr;
	    same = (vol != nullptr
		    && vol->readRaw (&pr, sizeof (pr), static_cast<off_t> (trkPages_[k].pageid) * vol->ioPageSize ())
			 == static_cast<ssize_t> (sizeof (pr))
		    && pr.pageid == trkPages_[k].pageid && pr.volid == vol->volId ());
	    if (same)
	      {
		uint64_t lsa = 0;
		std::memcpy (&lsa, &pr.lsa, sizeof (lsa));
		same = (lsa == trkLsa_[k]);
	      }
	  }
	if (same)
	  {
	    return 0;
	  }
      }

    rfTrackerWalked_ = true;
    trkPages_.clear ();
    trkLsa_.clear ();
    trkGen_++;

    VPID cur = first;
    int registered = 0;
    bool sawSkippedItem = false;
    bool tdeTracker = false;
    std::vector<VPID> seen;

    for (int guard = 0; guard < 4096 && !VPID_ISNULL (&cur); guard++)
      {
	if (isStopped ())
	  {
	    return -1;
	  }
	Volume *vol = vols_.findByVolId (cur.volid);
	if (vol == nullptr || !vol->readIoPage (cur.pageid, page.data ()))
	  {
	    break;
	  }
	const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (page.data ());
	if ((pr->pflag & 0x3) != 0)
	  {
	    tdeTracker = true;
	    break;
	  }
	const auto *extdata = reinterpret_cast<const FILE_EXTENSIBLE_DATA *> (page.data () + prv);
	const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
	const char *items = reinterpret_cast<const char *> (extdata) + alignedHdr;
	const int userLim = prv + vol->userSize ();
	if (pr->ptype != PAGE_FTAB || pr->pageid != cur.pageid || pr->volid != vol->volId ()
	    || extdata->size_of_item != static_cast<int> (sizeof (TrackItem)) || extdata->n_items < 0
	    || prv + alignedHdr > userLim)
	  {
	    break;
	  }
	const int maxItems = (userLim - prv - alignedHdr) / static_cast<int> (sizeof (TrackItem));
	int itemCount = extdata->n_items;
	if (itemCount > maxItems)
	  {
	    itemCount = maxItems;
	    sawSkippedItem = true;
	  }

	bool cycle = false;
	for (const auto &sp : seen)
	  {
	    if (VPID_EQ (&sp, &cur))
	      {
		cycle = true;
		break;
	      }
	  }
	if (cycle)
	  {
	    break;
	  }
	seen.push_back (cur);

	uint64_t lsa = 0;
	std::memcpy (&lsa, &pr->lsa, sizeof (lsa));
	trkPages_.push_back (cur);
	trkLsa_.push_back (lsa);

	for (int i = 0; i < itemCount; i++)
	  {
	    if (isStopped ())
	      {
		return -1;
	      }
	    TrackItem it;
	    std::memcpy (&it, items + i * sizeof (it), sizeof (it));
	    Volume *fv = vols_.findByVolId (it.volid);
	    if (fv == nullptr)
	      {
		sawSkippedItem = true;
		continue;
	      }
	    int idx = files_.writeFind (it.volid, it.fileid);
	    if (idx < 0)
	      {
		if (fv->refreshSkipped ())
		  {
		    sawSkippedItem = true;
		    continue;
		  }
		if (!readFileHeader (fv, it.fileid, FILE_LAST, hpage.data ()))
		  {
		    sawSkippedItem = true;
		    continue;
		  }
		idx = tryFileHeader (*fv, it.fileid, hpage.data ());
		if (idx < 0)
		  {
		    sawSkippedItem = true;
		    continue;
		  }
		registered++;
	      }
	    FileEntry &fe = files_.writeAt (idx);
	    fe.tracked = (it.isMarkedDeleted && (it.type == FILE_HEAP || it.type == FILE_HEAP_REUSE_SLOTS)) ? 2 : 1;
	    fe.trkSeen = trkGen_;
	  }
	cur = extdata->vpid_next;
      }

    if (!seen.empty () && VPID_ISNULL (&cur))
      {
	for (int k = 0; k < files_.writeCount (); k++)
	  {
	    if ((k & 63) == 0 && isStopped ())
	      {
		return -1;
	      }
	    FileEntry &fe = files_.writeAt (k);
	    if (!fe.isTombstone () && fe.trkSeen != trkGen_ && k != files_.writeTrackerSelfIndex ())
	      {
		if (fe.tracked != 0)
		  {
		    fe.hdrLsa = 0;
		  }
		fe.tracked = 0;
	      }
	  }
	if (sawSkippedItem)
	  {
	    invalidateTrackerCache ();
	  }
      }
    else
      {
	/* Incomplete walk (torn page, read error, cycle, or guard hit):
	 * never keep a truncated prefix as a valid tracker state. */
	trkPages_.clear ();
	trkLsa_.clear ();
	whyOut = tdeTracker ? "tracker page is TDE encrypted (cannot read)"
			    : (seen.empty () ? "first tracker page is not a tracker page"
					     : "tracker chain incomplete (torn page or read error)");
	return -1;
      }

    return registered;
  }

  void FileDiscovery::discoverTracker ()
  {
    if (noTracker_ || trackerState () != 0)
      {
	return;
      }
    std::string why;
    if (!locateTracker (trackerFirst_, why))
      {
	trackerWhy_ = why;
	trackerState_.store (-1, std::memory_order_release);
	return;
      }
    if (walkTracker (trackerFirst_, why) < 0)
      {
	trackerWhy_ = why;
	trackerState_.store (-1, std::memory_order_release);
	return;
      }
    int trackedCount = 0;
    for (int i = 0; i < files_.writeCount (); i++)
      {
	const FileEntry &fe = files_.writeAt (i);
	if (!fe.isTombstone () && fe.tracked != 0)
	  {
	    trackedCount++;
	  }
      }
    filesTracked_.store (trackedCount, std::memory_order_relaxed);
    trackerState_.store (1, std::memory_order_release);
  }

  void FileDiscovery::sampleTde (Volume &vol)
  {
    DKNSECTS step = vol.nSectTotal () / kTdeSampleSectors;
    if (step < 1)
      {
	step = 1;
      }
    const auto &w = vol.write ();
    for (DKNSECTS s = 0; s < vol.nSectTotal (); s += step)
      {
	const long lp = static_cast<long> (s) * kSectNPages;
	if (lp > INT32_MAX || !w.stab[static_cast<size_t> (s)] || w.owner[static_cast<size_t> (s)] < 0
	    || static_cast<PAGEID> (lp) <= vol.sysLastPage ())
	  {
	    continue;
	  }
	FILEIO_PAGE_RESERVED prvArea;
	const PAGEID pageid = static_cast<PAGEID> (lp);
	if (vol.readRaw (&prvArea, sizeof (prvArea), static_cast<off_t> (pageid) * vol.ioPageSize ())
	    != static_cast<ssize_t> (sizeof (prvArea)))
	  {
	    return;
	  }
	if ((prvArea.pflag & 0x3) != 0 && prvArea.pageid == pageid && prvArea.volid == vol.volId ())
	  {
	    vol.recordTdePage (s, 0);
	  }
      }
  }

  long FileDiscovery::countUnownedSectors () const noexcept
  {
    long n = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	if (v.stabOutOfRange ())
	  {
	    continue;
	  }
	const auto &w = v.write ();
	for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	  {
	    if (w.stab[static_cast<size_t> (s)] && w.owner[static_cast<size_t> (s)] < 0 && !v.isSystemSector (s))
	      {
		n++;
	      }
	  }
      }
    return n;
  }

  bool FileDiscovery::discoverFromPass (int firstPass)
  {
    if (firstPass == 0)
      {
	writeDupSectorClaims_ = 0;
	writeFirstDupVol_ = -1;
	writeFirstDupSect_ = -1;
	discoverTracker ();
      }
    for (int pass = firstPass; pass < 2; pass++)
      {
	if (pass == 1 && !fullSweep_)
	  {
	    const long left = countUnownedSectors ();
	    sweepLeft_ = (left > kAutoSweepMax) ? left : 0;
	    if (left == 0 || left > kAutoSweepMax)
	      {
		break;
	      }
	  }
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    Volume &vol = vols_.at (vi);
	    const auto &w = vol.write ();
	    std::vector<char> iopage (static_cast<size_t> (vol.ioPageSize ()));
	    const bool canFadvise = vol.mincoreTrusted ();
	    std::unordered_map<DKNSECTS, ColdRangeSnap> pfCold;
	    DKNSECTS pfTo = 0;
	    const int pfWindow = (pass == 0) ? 32 : 2;
	    for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	      {
		if (!w.stab[static_cast<size_t> (s)] || w.owner[static_cast<size_t> (s)] >= 0)
		  {
		    continue;
		  }
		/* Rolling small lookahead window avoids flooding the kernel page cache on huge volumes.
		 * Only prefetch and DONTNEED when mincore is trusted, returning only previously-cold pages. */
		if (canFadvise && s >= pfTo)
		  {
		    const int vfd = vol.isTempPurpose () ? vol.rawFd () : vol.fd ();
		    int n = 0;
		    for (DKNSECTS a = s; a < vol.nSectTotal () && n < pfWindow; a++)
		      {
			if (w.stab[static_cast<size_t> (a)] && w.owner[static_cast<size_t> (a)] < 0)
			  {
			    const long lpg = static_cast<long> (a) * kSectNPages;
			    if (lpg <= INT32_MAX && vfd >= 0)
			      {
				const off_t off = static_cast<off_t> (lpg) * vol.ioPageSize ();
				const size_t len = (pass == 0) ? static_cast<size_t> (vol.ioPageSize ())
							       : static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
				ColdRangeSnap snap;
				if (snapshotColdPages (vfd, off, len, snap))
				  {
				    pfCold[a] = std::move (snap);
				    (void) posix_fadvise (vfd, off, static_cast<off_t> (len), POSIX_FADV_WILLNEED);
				  }
				n++;
			      }
			  }
			pfTo = a + 1;
		      }
		  }
		if (pass == 0)
		  {
		    probeSectors_.fetch_add (1, std::memory_order_relaxed);
		  }
		probeSector (vol, s, iopage.data (), (pass == 0) ? 1 : kSectNPages);
		if (canFadvise)
		  {
		    auto it = pfCold.find (s);
		    if (it != pfCold.end ())
		      {
			const int vfd = vol.isTempPurpose () ? vol.rawFd () : vol.fd ();
			returnColdPages (vfd, it->second);
			pfCold.erase (it);
		      }
		  }
	      }
	    if (canFadvise && !pfCold.empty ())
	      {
		const int vfd = vol.isTempPurpose () ? vol.rawFd () : vol.fd ();
		for (const auto &kv : pfCold)
		  {
		    returnColdPages (vfd, kv.second);
		  }
	      }
	    if (pass == 0)
	      {
		sampleTde (vol);
	      }
	  }
      }
    publishDupStats ();
    return true;
  }

  bool FileDiscovery::discoverAll ()
  {
    const bool ok = discoverFromPass (0);
    if (ok)
      {
	captureRefreshSnap (false);
      }
    return ok;
  }

  std::string FileDiscovery::resolveLgatPath () const
  {
    if (!vols_.activeLogPath ().empty ())
      {
	return vols_.activeLogPath ();
      }
    std::string lgPath;
    if (!vols_.vinfPath ().empty () && DatabaseConfig::findPathInVinf (vols_.vinfPath (), kActiveLogVolId, lgPath))
      {
	return lgPath;
      }
    return {};
  }

  bool FileDiscovery::captureVolSigs (std::vector<VolStatSig> &out, bool &hasTempOut) const
  {
    out.clear ();
    hasTempOut = false;
    out.reserve (static_cast<size_t> (vols_.count ()));
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &vol = vols_.at (vi);
	if (vol.isTempPurpose () || vol.stabOutOfRange ())
	  {
	    hasTempOut = true;
	    return false;
	  }
	struct stat st{};
	const int rfd = vol.rawFd ();
	if ((rfd >= 0 ? fstat (rfd, &st) : stat (vol.path ().c_str (), &st)) != 0)
	  {
	    return false;
	  }
	VolStatSig sig;
	sig.volid = vol.volId ();
	sig.instanceId = vol.instanceId ();
	sig.nSectTotal = vol.nSectTotal ();
	sig.size = static_cast<int64_t> (st.st_size);
	sig.mtimeSec = static_cast<int64_t> (st.st_mtim.tv_sec);
	sig.mtimeNsec = static_cast<int64_t> (st.st_mtim.tv_nsec);
	out.push_back (sig);
      }
    return !out.empty ();
  }

  void FileDiscovery::captureRefreshSnap (bool hadSkipped)
  {
    hasPrevRefreshSnap_ = false;
    prevHadSkipped_ = hadSkipped;
    prevVolSig_.clear ();
    prevLogLsa_ = ActiveLogLsaSnapshot{};
    if (hadSkipped || vols_.count () == 0)
      {
	return;
      }
    bool hasTemp = false;
    if (!captureVolSigs (prevVolSig_, hasTemp) || hasTemp)
      {
	prevVolSig_.clear ();
	return;
      }
    const std::string lg = resolveLgatPath ();
    if (lg.empty () || !DatabaseConfig::readActiveLogLsa (lg, prevLogLsa_))
      {
	prevVolSig_.clear ();
	prevLogLsa_ = ActiveLogLsaSnapshot{};
	return;
      }
    hasPrevRefreshSnap_ = true;
  }

  bool FileDiscovery::tryGlobalRefreshShortCircuit ()
  {
    if (!hasPrevRefreshSnap_ || prevHadSkipped_ || vols_.count () == 0)
      {
	return false;
      }
    const std::string lg = resolveLgatPath ();
    if (lg.empty ())
      {
	return false;
      }
    ActiveLogLsaSnapshot curLsa;
    if (!DatabaseConfig::readActiveLogLsa (lg, curLsa) || !(curLsa == prevLogLsa_))
      {
	return false;
      }
    bool hasTemp = false;
    std::vector<VolStatSig> curSigs;
    if (!captureVolSigs (curSigs, hasTemp) || hasTemp || curSigs != prevVolSig_)
      {
	return false;
      }
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	vols_.at (vi).preserveReadIntoWrite ();
      }
    long activeFiles = 0;
    const int nf = files_.writeCount ();
    for (int fi = 0; fi < nf; fi++)
      {
	if (!files_.writeAt (fi).isTombstone ())
	  {
	    activeFiles++;
	  }
      }
    rfCached_ = activeFiles;
    rfWalked_ = 0;
    rfTrackerWalked_ = false;
    publishIoFail (-1, 0);
    return true;
  }

  void FileDiscovery::beginProgressive ()
  {
    writeDupSectorClaims_ = 0;
    writeFirstDupVol_ = -1;
    writeFirstDupSect_ = -1;
    publishDupStats ();
    scanPosByVol_.clear ();
    pass1PosByVol_.clear ();
    pass1Active_ = false;
    int64_t total = 0;
    scanProbed_.store (0, std::memory_order_relaxed);
    scanSliceGen_.fetch_add (1, std::memory_order_relaxed);
    scanPref_.store (0, std::memory_order_relaxed);
    trackerDoneInProgressive_ = false;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	scanPosByVol_[v.volId ()] = ScanCursor{v.instanceId (), 0};
	for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	  {
	    total += v.read ().stab[static_cast<size_t> (s)];
	  }
      }
    scanTotal_.store (total, std::memory_order_relaxed);
    /* Tracker discovery is deferred to the first progressive slice on Worker A
     * so the first TUI frame paints immediately and respects backup/recovery hold. */
    scanActive_.store (true, std::memory_order_relaxed);
  }

  void FileDiscovery::syncVolumeList ()
  {
    std::unordered_set<INT16> liveIds;
    liveIds.reserve (static_cast<size_t> (vols_.count ()));
    int64_t newTotal = 0;
    int64_t newProbed = 0;
    bool needPass0 = false;

    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	const INT16 vid = v.volId ();
	liveIds.insert (vid);
	ScanCursor &c0 = scanPosByVol_[vid];
	if (c0.volInstanceId != v.instanceId ())
	  {
	    c0.volInstanceId = v.instanceId ();
	    c0.pos = 0;
	  }
	if (c0.pos > v.nSectTotal ())
	  {
	    c0.pos = v.nSectTotal ();
	  }
	if (c0.pos < v.nSectTotal ())
	  {
	    needPass0 = true;
	  }
	ScanCursor &c1 = pass1PosByVol_[vid];
	if (c1.volInstanceId != v.instanceId ())
	  {
	    c1.volInstanceId = v.instanceId ();
	    c1.pos = 0;
	  }
	if (c1.pos > v.nSectTotal ())
	  {
	    c1.pos = v.nSectTotal ();
	  }
	const auto &stab = v.read ().stab;
	for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	  {
	    if (stab[static_cast<size_t> (s)])
	      {
		newTotal++;
		if (s < c0.pos)
		  {
		    newProbed++;
		  }
	      }
	  }
      }

    for (auto it = scanPosByVol_.begin (); it != scanPosByVol_.end ();)
      {
	it = liveIds.count (it->first) ? std::next (it) : scanPosByVol_.erase (it);
      }
    for (auto it = pass1PosByVol_.begin (); it != pass1PosByVol_.end ();)
      {
	it = liveIds.count (it->first) ? std::next (it) : pass1PosByVol_.erase (it);
      }

    scanTotal_.store (newTotal, std::memory_order_relaxed);
    scanProbed_.store (newProbed, std::memory_order_relaxed);
    if (pass1Active_ && needPass0)
      {
	pass1Active_ = false;
      }
    hasPrevRefreshSnap_ = false;
    invalidateTrackerCache ();
    scanSliceGen_.fetch_add (1, std::memory_order_release);
  }

  int FileDiscovery::scanOrder (int oi) const noexcept
  {
    const int pref = scanPref_.load (std::memory_order_relaxed);
    if (oi == 0)
      {
	return pref;
      }
    int lo = 0;
    int hi = vols_.count () - 1;
    bool fromLo = true;
    while (lo <= hi)
      {
	const int v = fromLo ? lo++ : hi--;
	fromLo = !fromLo;
	if (v == pref)
	  {
	    continue;
	  }
	if (--oi == 0)
	  {
	    return v;
	  }
      }
    return pref;
  }

  void FileDiscovery::abortScan () noexcept
  {
    pass1Active_ = false;
    finishScan ();
  }

  bool FileDiscovery::stepProgressive (long budget, bool userIdle, bool workerThreadsActive, bool ioBusy,
				       IoThrottle *throttle)
  {
    if (!isScanActive () || isStopped ())
      {
	return false;
      }

    /* Run tracker + TDE sample lazily on the first background slice (respecting hold). */
    if (!trackerDoneInProgressive_)
      {
	trackerDoneInProgressive_ = true;
	discoverTracker ();
	if (isStopped ())
	  {
	    return false;
	  }
	if (trackerState () == 1)
	  {
	    for (int vi = 0; vi < vols_.count (); vi++)
	      {
		if (isStopped ())
		  {
		    return false;
		  }
		sampleTde (vols_.at (vi));
	      }
	  }
      }

    struct timespec t0, tn;
    clock_gettime (CLOCK_MONOTONIC, &t0);

    std::vector<char> iopage (static_cast<size_t> (vols_.maxIoPageSize ()));
    if (!pass1Active_)
      {
	for (int oi = 0; oi < vols_.count () && budget > 0; oi++)
	  {
	    const int vi = scanOrder (oi);
	    if (vi < 0 || vi >= vols_.count ())
	      {
		continue;
	      }
	    Volume &vol = vols_.at (vi);
	    ScanCursor &cur0 = scanPosByVol_[vol.volId ()];
	    cur0.volInstanceId = vol.instanceId ();
	    DKNSECTS &pos = cur0.pos;
	    if (pos >= vol.nSectTotal ())
	      {
		continue;
	      }
	    const auto &w = vol.write ();
	    const bool canFadvise = vol.mincoreTrusted ();
	    std::unordered_map<DKNSECTS, ColdRangeSnap> pfCold;
	    long b0 = (ioBusy || !canFadvise) ? 0L : std::min (budget, 32L);
	    const int vfd0 = canFadvise ? (vol.isTempPurpose () ? vol.rawFd () : vol.fd ()) : -1;
	    for (DKNSECTS ahead = pos; ahead < vol.nSectTotal () && b0 > 0;)
	      {
		const DKNSECTS run0 = ahead;
		while (ahead < vol.nSectTotal () && b0 > 0 && w.stab[static_cast<size_t> (ahead)]
		       && w.owner[static_cast<size_t> (ahead)] < 0)
		  {
		    ahead++;
		    b0--;
		  }
		if (ahead > run0 && vfd0 >= 0)
		  {
		    for (DKNSECTS pf = run0; pf < ahead; pf++)
		      {
			const off_t off = static_cast<off_t> (pf) * kSectNPages * vol.ioPageSize ();
			const size_t len = static_cast<size_t> (vol.ioPageSize ());
			ColdRangeSnap snap;
			if (snapshotColdPages (vfd0, off, len, snap))
			  {
			    pfCold[pf] = std::move (snap);
			    (void) posix_fadvise (vfd0, off, static_cast<off_t> (len), POSIX_FADV_WILLNEED);
			  }
		      }
		  }
		else if (ahead == run0)
		  {
		    ahead++;
		  }
	      }

	    while (pos < vol.nSectTotal () && budget > 0)
	      {
		if (isStopped ())
		  {
		    for (const auto &kv : pfCold)
		      {
			returnColdPages (vfd0, kv.second);
		      }
		    publishDupStats ();
		    return false;
		  }
		const DKNSECTS s = pos++;
		if (!w.stab[static_cast<size_t> (s)])
		  {
		    continue;
		  }
		if (w.owner[static_cast<size_t> (s)] >= 0)
		  {
		    scanProbed_.fetch_add (1, std::memory_order_relaxed);
		    continue;
		  }
		budget--;
		const int64_t probed = scanProbed_.fetch_add (1, std::memory_order_relaxed) + 1;
		probeSectors_.fetch_add (1, std::memory_order_relaxed);
		ColdRangeSnap localSnap;
		auto pfIt = pfCold.find (s);
		const bool haveLocal = (canFadvise && pfIt == pfCold.end () && vfd0 >= 0
					&& snapshotColdPages (vfd0,
							      static_cast<off_t> (s) * kSectNPages * vol.ioPageSize (),
							      static_cast<size_t> (vol.ioPageSize ()), localSnap));
		probeSector (vol, s, iopage.data (), 1, throttle);
		if (pfIt != pfCold.end ())
		  {
		    returnColdPages (vfd0, pfIt->second);
		    pfCold.erase (pfIt);
		  }
		else if (haveLocal)
		  {
		    returnColdPages (vfd0, localSnap);
		  }

		const int64_t checkMask = (!userIdle || ioBusy) ? 0x07 : 0x3F;
		if ((probed & checkMask) == 0)
		  {
		    clock_gettime (CLOCK_MONOTONIC, &tn);
		    const long elapsedMs = (tn.tv_sec - t0.tv_sec) * 1000 + (tn.tv_nsec - t0.tv_nsec) / 1000000;
		    if (elapsedMs > (userIdle ? 300 : 50))
		      {
			budget = 0;
			break;
		      }
		    if (!workerThreadsActive)
		      {
			fd_set rf;
			struct timeval tv = {0, 0};
			FD_ZERO (&rf);
			FD_SET (0, &rf);
			if (select (1, &rf, nullptr, nullptr, &tv) > 0)
			  {
			    budget = 0;
			    break;
			  }
		      }
		  }
	      }
	    for (const auto &kv : pfCold)
	      {
		returnColdPages (vfd0, kv.second);
	      }
	  }

	if (!workerThreadsActive)
	  {
	    publishScanSlice ();
	  }
	publishDupStats ();
	for (int oi = 0; oi < vols_.count (); oi++)
	  {
	    const Volume &v = vols_.at (oi);
	    if (scanPosByVol_[v.volId ()].pos < v.nSectTotal ())
	      {
		return false;
	      }
	  }

	if (trackerState () != 1)
	  {
	    for (int vi = 0; vi < vols_.count (); vi++)
	      {
		sampleTde (vols_.at (vi));
	      }
	  }

	const long left = countUnownedSectors ();
	sweepLeft_.store ((!fullSweep_ && left > kAutoSweepMax) ? left : 0, std::memory_order_relaxed);
	if (left > 0 && (fullSweep_ || left <= kAutoSweepMax))
	  {
	    pass1Active_ = true;
	    pass1PosByVol_.clear ();
	    for (int vi = 0; vi < vols_.count (); vi++)
	      {
		const Volume &v1 = vols_.at (vi);
		pass1PosByVol_[v1.volId ()] = ScanCursor{v1.instanceId (), 0};
	      }
	    if (!workerThreadsActive)
	      {
		publishScanSlice ();
	      }
	    return false;
	  }

	if (!workerThreadsActive)
	  {
	    finishScan ();
	  }
	return true;
      }

    /* Pass 1: incremental multi-page sector sweep gated by budget, hold_, and io_.isBusy(). */
    long sectBudget = std::max<long> (1, budget / kSectNPages);
    const long limMs = workerThreadsActive ? (userIdle ? 300 : 50) : (userIdle ? 80 : 12);

    for (int oi = 0; oi < vols_.count () && sectBudget > 0; oi++)
      {
	const int vi = scanOrder (oi);
	if (vi < 0 || vi >= vols_.count ())
	  {
	    continue;
	  }
	Volume &vol = vols_.at (vi);
	ScanCursor &cur1 = pass1PosByVol_[vol.volId ()];
	cur1.volInstanceId = vol.instanceId ();
	DKNSECTS &pos = cur1.pos;
	if (pos >= vol.nSectTotal ())
	  {
	    continue;
	  }
	const auto &w = vol.write ();
	const bool canFadvise = vol.mincoreTrusted ();
	const int vfd1 = canFadvise ? (vol.isTempPurpose () ? vol.rawFd () : vol.fd ()) : -1;
	std::unordered_map<DKNSECTS, ColdRangeSnap> pfCold1;
	DKNSECTS ahead = pos;
	for (long b1 = (ioBusy || !canFadvise) ? 0L : std::min (sectBudget, 2L); ahead < vol.nSectTotal () && b1 > 0;
	     ahead++)
	  {
	    if (w.stab[static_cast<size_t> (ahead)] && w.owner[static_cast<size_t> (ahead)] < 0 && vfd1 >= 0)
	      {
		const off_t off = static_cast<off_t> (ahead) * kSectNPages * vol.ioPageSize ();
		const size_t len = static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
		ColdRangeSnap snap;
		if (snapshotColdPages (vfd1, off, len, snap))
		  {
		    pfCold1[ahead] = std::move (snap);
		    (void) posix_fadvise (vfd1, off, static_cast<off_t> (len), POSIX_FADV_WILLNEED);
		  }
		b1--;
	      }
	  }

	while (pos < vol.nSectTotal () && sectBudget > 0)
	  {
	    if (isStopped ())
	      {
		for (const auto &kv : pfCold1)
		  {
		    returnColdPages (vfd1, kv.second);
		  }
		publishDupStats ();
		return false;
	      }
	    const DKNSECTS s = pos++;
	    if (!w.stab[static_cast<size_t> (s)] || w.owner[static_cast<size_t> (s)] >= 0)
	      {
		continue;
	      }
	    sectBudget--;
	    ColdRangeSnap localSnap;
	    auto pfIt = pfCold1.find (s);
	    const bool haveLocal = (canFadvise && pfIt == pfCold1.end () && vfd1 >= 0
				    && snapshotColdPages (vfd1,
							  static_cast<off_t> (s) * kSectNPages * vol.ioPageSize (),
							  static_cast<size_t> (kSectNPages)
							    * static_cast<size_t> (vol.ioPageSize ()),
							  localSnap));
	    probeSector (vol, s, iopage.data (), kSectNPages, throttle);
	    if (pfIt != pfCold1.end ())
	      {
		returnColdPages (vfd1, pfIt->second);
		pfCold1.erase (pfIt);
	      }
	    else if (haveLocal)
	      {
		returnColdPages (vfd1, localSnap);
	      }

	    clock_gettime (CLOCK_MONOTONIC, &tn);
	    const long elapsedMs = (tn.tv_sec - t0.tv_sec) * 1000 + (tn.tv_nsec - t0.tv_nsec) / 1000000;
	    if (elapsedMs >= limMs)
	      {
		sectBudget = 0;
		break;
	      }
	    if (!workerThreadsActive)
	      {
		fd_set rf;
		struct timeval tv = {0, 0};
		FD_ZERO (&rf);
		FD_SET (0, &rf);
		if (select (1, &rf, nullptr, nullptr, &tv) > 0)
		  {
		    sectBudget = 0;
		    break;
		  }
	      }
	  }
	for (const auto &kv : pfCold1)
	  {
	    returnColdPages (vfd1, kv.second);
	  }
      }

    if (!workerThreadsActive)
      {
	publishScanSlice ();
      }
    for (int oi = 0; oi < vols_.count (); oi++)
      {
	const Volume &v = vols_.at (oi);
	if (pass1PosByVol_[v.volId ()].pos < v.nSectTotal ())
	  {
	    return false;
	  }
      }

    pass1Active_ = false;
    publishDupStats ();
    if (!workerThreadsActive)
      {
	finishScan ();
      }
    return true;
  }

  bool FileDiscovery::refresh (bool *ioErrOut, const std::atomic<bool> *stopFlag)
  {
    if (ioErrOut != nullptr)
      {
	*ioErrOut = false;
      }
    const std::atomic<bool> *prevStop = stopFlag_;
    if (stopFlag != nullptr)
      {
	stopFlag_ = stopFlag;
      }
    if (tryGlobalRefreshShortCircuit ())
      {
	return true;
      }
    struct RefreshGuard
    {
      VolumeRepository &vols;
      const std::atomic<bool> *&slot;
      const std::atomic<bool> *prev;
      ~RefreshGuard ()
      {
	for (int i = 0; i < vols.count (); i++)
	  {
	    vols.at (i).setRefreshSkipped (false);
	  }
	slot = prev;
      }
    } guard{vols_, stopFlag_, prevStop};

    writeDupSectorClaims_ = 0;
    writeFirstDupVol_ = -1;
    writeFirstDupSect_ = -1;
    INT16 writeIoFailVol = -1;
    int writeIoFailErrno = 0;

    const int prv = userAreaOffset ();
    int okCount = 0;
    bool anyIoErr = false;
    bool anySkipped = false;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	if (isStopped ())
	  {
	    return false;
	  }
	Volume &vol = vols_.at (vi);
	vol.setRefreshSkipped (false);
	bool oom = false;
	(void) vol.refreshHeaderForWrite (&oom);
	if (oom)
	  {
	    return false;
	  }
	if (vol.stabOutOfRange ())
	  {
	    vol.preserveReadIntoWrite ();
	    vol.setRefreshSkipped (true);
	    anySkipped = true;
	    okCount++;
	    continue;
	  }
	errno = 0;
	if (!vol.readSectorTable ())
	  {
	    const int savedErr = errno ? errno : EIO;
	    if (writeIoFailVol < 0)
	      {
		writeIoFailVol = vol.volId ();
		writeIoFailErrno = savedErr;
	      }
	    vol.preserveReadIntoWrite ();
	    vol.setRefreshSkipped (true);
	    anySkipped = true;
	    anyIoErr = true;
	    continue;
	  }
	okCount++;
      }
    if (anyIoErr && ioErrOut != nullptr)
      {
	*ioErrOut = true;
      }
    if (vols_.count () > 0 && okCount == 0)
      {
	publishIoFail (writeIoFailVol, writeIoFailErrno);
	return false;
      }
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (!vol.refreshSkipped ())
	  {
	    vol.write ().resetForRefresh ();
	  }
      }
    if (anySkipped)
      {
	const int curFiles = files_.writeCount ();
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    Volume &sv = vols_.at (vi);
	    if (!sv.refreshSkipped ())
	      {
		continue;
	      }
	    auto &w = sv.write ();
	    const DKNSECTS ns = sv.writeNSectTotal ();
	    for (DKNSECTS s = 0; s < ns; s++)
	      {
		const int ow = w.owner[static_cast<size_t> (s)];
		if (ow >= 0 && (ow >= curFiles || files_.writeAt (ow).isTombstone ()))
		  {
		    const size_t sid = static_cast<size_t> (s);
		    w.owner[sid] = -1;
		    w.alloc[sid] = 0;
		    w.pagebm[sid] = 0;
		    if (sid < w.ownerUnverified.size ())
		      {
			w.ownerUnverified[sid] = 0;
		      }
		  }
	      }
	  }
      }

    /* Always allocate iopage buffer (64KB) so the delta probe at the end ALWAYS runs
     * even when 100% of known files hit their LSA cache. */
    std::vector<char> iopage (static_cast<size_t> (std::max (64 * 1024, vols_.maxIoPageSize ())));

    rfEpoch_++;
    rfCached_ = 0;
    rfWalked_ = 0;
    rfTrackerWalked_ = false;
    const int existingCount = files_.writeCount ();
    if (trackerState () == 1)
      {
	std::string why;
	const int reg = walkTracker (trackerFirst_, why);
	if (reg > 0)
	  {
	    rfWalked_ += reg;
	  }
      }
    else if (!noTracker_ && trackerState () == -1)
      {
	VPID retryFirst{-1, -1};
	std::string why;
	int reg = 0;
	if (locateTracker (retryFirst, why) && (reg = walkTracker (retryFirst, why)) >= 0)
	  {
	    if (reg > 0)
	      {
		rfWalked_ += reg;
	      }
	    trackerFirst_ = retryFirst;
	    trackerWhy_.clear ();
	    int trackedCount = 0;
	    for (int i = 0; i < files_.writeCount (); i++)
	      {
		const FileEntry &fe = files_.writeAt (i);
		if (!fe.isTombstone () && fe.tracked != 0)
		  {
		    trackedCount++;
		  }
	      }
	    filesTracked_.store (trackedCount, std::memory_order_relaxed);
	    trackerState_.store (1, std::memory_order_release);
	  }
      }

    /* Mark invalidated / identity-changed file indices during the fi loop and sweep skipped
     * volumes once before the delta probe (O(D + S_skip) instead of O(D * S_skip)). */
    std::vector<uint8_t> clearedOwners;
    std::vector<int> skippedHdrFiles;
    bool anyCleared = false;
    auto clearSkippedOwners = [&] (int fi) {
      if (!anySkipped || fi < 0 || fi >= existingCount)
	{
	  return;
	}
      if (clearedOwners.empty ())
	{
	  clearedOwners.assign (static_cast<size_t> (existingCount), 0);
	}
      clearedOwners[static_cast<size_t> (fi)] = 1;
      anyCleared = true;
    };
    auto invalidateFile = [&] (int fi) {
      clearSkippedOwners (fi);
      files_.writeInvalidate (fi);
    };

    auto reapplySects = [&] (FileEntry &f, int fi, bool invalidateIfEmpty, bool onlySkippedVols = false) {
      f.allocPages = 0;
      f.sectorsSeen = 0;
      bool staleSect = false;
      for (const auto &sr : f.sects)
	{
	  Volume *sv = vols_.findByVolId (sr.volid);
	  if (sv == nullptr || sr.sectid < 0 || sr.sectid >= sv->writeNSectTotal ())
	    {
	      staleSect = true;
	      continue;
	    }
	  auto &w = sv->write ();
	  const size_t sid = static_cast<size_t> (sr.sectid);
	  if (sv->refreshSkipped ())
	    {
	      if (w.owner[sid] == fi)
		{
		  f.sectorsSeen++;
		  f.allocPages += w.alloc[sid];
		}
	      continue;
	    }
	  if (onlySkippedVols)
	    {
	      continue;
	    }
	  if (!w.stab[sid] || (w.owner[sid] >= 0 && w.owner[sid] != fi))
	    {
	      if (w.stab[sid] && w.owner[sid] >= 0 && w.owner[sid] != fi)
		{
		  recordDupSector (sv->volId (), sr.sectid);
		}
	      staleSect = true;
	      continue;
	    }
	  const int np = __builtin_popcountll (sr.bitmap);
	  if (w.owner[sid] != fi)
	    {
	      w.owner[sid] = fi;
	      w.pagebm[sid] = sr.bitmap;
	      w.alloc[sid] = np;
	      f.sectorsSeen++;
	      f.allocPages += np;
	    }
	  else
	    {
	      const int prevAlloc = w.alloc[sid];
	      w.pagebm[sid] |= sr.bitmap;
	      const int nextAlloc = __builtin_popcountll (w.pagebm[sid]);
	      w.alloc[sid] = nextAlloc;
	      f.allocPages += (nextAlloc - prevAlloc);
	    }
	}
      if (staleSect)
	{
	  f.hdrLsa = 0;
	}
      if (invalidateIfEmpty && f.sectorsSeen == 0 && f.nSectorTotal > 0)
	{
	  invalidateFile (fi);
	}
    };

    for (int fi = 0; fi < existingCount; fi++)
      {
	if ((fi & 63) == 0 && isStopped ())
	  {
	    return false;
	  }
	FileEntry &f = files_.writeAt (fi);
	if (f.isTombstone () || f.refreshedGen == rfEpoch_)
	  {
	    continue;
	  }
	Volume *vol = vols_.findByVolId (f.vfid.volid);
	if (vol == nullptr)
	  {
	    invalidateFile (fi);
	    continue;
	  }
	if (vol->refreshSkipped ())
	  {
	    reapplySects (f, fi, false, true);
	    skippedHdrFiles.push_back (fi);
	    rfCached_++;
	    continue;
	  }
	const DKNSECTS hdrSect = f.vfid.fileid / kSectNPages;
	if (hdrSect >= 0 && hdrSect < vol->writeNSectTotal () && !vol->write ().stab[static_cast<size_t> (hdrSect)])
	  {
	    invalidateFile (fi);
	    continue;
	  }

	FILEIO_PAGE_RESERVED pr;
	if (!f.sects.empty () && f.hdrLsa != 0
	    && vol->readRaw (&pr, sizeof (pr), static_cast<off_t> (f.vfid.fileid) * vol->ioPageSize ())
		 == static_cast<ssize_t> (sizeof (pr))
	    && pr.pageid == f.vfid.fileid && pr.volid == f.vfid.volid)
	  {
	    uint64_t lsaNow = 0;
	    std::memcpy (&lsaNow, &pr.lsa, sizeof (lsaNow));
	    if (lsaNow == f.hdrLsa)
	      {
		reapplySects (f, fi, true);
		rfCached_++;
		continue;
	      }
	  }

	if (!vol->readIoPage (f.vfid.fileid, iopage.data ()))
	  {
	    invalidateFile (fi);
	    continue;
	  }
	const auto *fhead = reinterpret_cast<const FILE_HEADER *> (iopage.data () + prv);
	if (fhead->self.fileid != f.vfid.fileid || fhead->self.volid != f.vfid.volid)
	  {
	    invalidateFile (fi);
	    continue;
	  }
	const OID newClassOid = FileEntry::extractClassOid (*fhead);
	const INT32 rawType = readRawFileType (*fhead);
	const bool identityChanged = (rawType != static_cast<INT32> (f.ftype))
				     || (fhead->time_creation != f.timeCreation)
				     || (fhead->vpid_sticky_first.pageid != f.rootPage)
				     || !OID_EQ (&newClassOid, &f.classOid);
	if (identityChanged)
	  {
	    if (rawType < static_cast<INT32> (FILE_TRACKER) || rawType >= static_cast<INT32> (FILE_LAST)
		|| fhead->n_sector_total <= 0 || fhead->n_page_total < 0)
	      {
		invalidateFile (fi);
		continue;
	      }
	    clearSkippedOwners (fi);
	    const bool justTracked
		= (rfTrackerWalked_ && trackerState () == 1 && f.trkSeen == trkGen_ && f.tracked != 0);
	    const unsigned char savedTracked = f.tracked;
	    const unsigned savedTrkSeen = f.trkSeen;
	    f.fillFromHeader (*fhead);
	    const bool badDeletedReuse
		= (justTracked && savedTracked == 2 && f.ftype != FILE_HEAP && f.ftype != FILE_HEAP_REUSE_SLOTS);
	    if (justTracked && !badDeletedReuse)
	      {
		f.tracked = savedTracked;
		f.trkSeen = savedTrkSeen;
	      }
	    else
	      {
		f.tracked = 0;
		f.trkSeen = 0;
		if (!rfTrackerWalked_ || badDeletedReuse)
		  {
		    invalidateTrackerCache ();
		  }
	      }
	  }
	f.nPageTotal = fhead->n_page_total;
	f.nPageUser = fhead->n_page_user;
	f.nPageFtab = fhead->n_page_ftab;
	f.nPageFree = fhead->n_page_free;
	f.nSectorTotal = fhead->n_sector_total;
	f.allocPages = 0;
	f.sectorsSeen = 0;
	f.sects.clear ();

	bool complete = true;
	if (fhead->offset_to_partial_ftab >= 0)
	  {
	    if (!walkExtdata (*vol, iopage.data (), fhead->offset_to_partial_ftab, true, fi, identityChanged))
	      {
		complete = false;
	      }
	  }
	if (fhead->offset_to_full_ftab >= 0)
	  {
	    if (!walkExtdata (*vol, iopage.data (), fhead->offset_to_full_ftab, false, fi, identityChanged))
	      {
		complete = false;
	      }
	  }
	/* Only cache the sector list if BOTH tables walked to completion. */
	f.hdrLsa = complete ? LsaUtil::headerLsaForCache (iopage.data ()) : 0;
	rfWalked_++;
      }

    if (anyCleared)
      {
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    Volume &sv = vols_.at (vi);
	    if (!sv.refreshSkipped ())
	      {
		continue;
	      }
	    auto &w = sv.write ();
	    const DKNSECTS ns = sv.writeNSectTotal ();
	    for (DKNSECTS s = 0; s < ns; s++)
	      {
		if ((s & 4095) == 0 && isStopped ())
		  {
		    return false;
		  }
		const int ow = w.owner[static_cast<size_t> (s)];
		if (ow >= 0 && ow < existingCount && clearedOwners[static_cast<size_t> (ow)] != 0)
		  {
		    const size_t sid = static_cast<size_t> (s);
		    w.owner[sid] = -1;
		    w.alloc[sid] = 0;
		    w.pagebm[sid] = 0;
		    if (sid < w.ownerUnverified.size ())
		      {
			w.ownerUnverified[sid] = 0;
		      }
		  }
	      }
	  }
      }

    if (trackerState () == 1)
      {
	int trackedCount = 0;
	for (int k = 0; k < files_.writeCount (); k++)
	  {
	    const FileEntry &fe = files_.writeAt (k);
	    if (!fe.isTombstone () && fe.tracked != 0)
	      {
		trackedCount++;
	      }
	  }
	filesTracked_.store (trackedCount, std::memory_order_relaxed);
      }

    /* Delta probe: any reserved sector still unowned (new files / new extents). */
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (vol.refreshSkipped ())
	  {
	    continue;
	  }
	const auto &w = vol.write ();
	for (DKNSECTS sct = 0; sct < vol.writeNSectTotal (); sct++)
	  {
	    if ((sct & 31) == 0 && isStopped ())
	      {
		return false;
	      }
	    if (!w.stab[static_cast<size_t> (sct)] || w.owner[static_cast<size_t> (sct)] >= 0)
	      {
		continue;
	      }
	    probeSector (vol, sct, iopage.data (), 1);
	  }
      }

    /* Low-priority fallback for live files whose header volume was refresh-skipped:
     * only claim sectors on readable volumes that remain unowned after live walks and
     * the delta probe, and mark them unverified so UI/JSON distinguish them cleanly. */
    for (int fi : skippedHdrFiles)
      {
	FileEntry &f = files_.writeAt (fi);
	if (f.isTombstone ())
	  {
	    continue;
	  }
	for (const auto &sr : f.sects)
	  {
	    Volume *sv = vols_.findByVolId (sr.volid);
	    if (sv == nullptr || sv->refreshSkipped () || sr.sectid < 0 || sr.sectid >= sv->writeNSectTotal ())
	      {
		continue;
	      }
	    auto &w = sv->write ();
	    const size_t sid = static_cast<size_t> (sr.sectid);
	    if (!w.stab[sid] || w.owner[sid] != -1)
	      {
		continue;
	      }
	    const int np = __builtin_popcountll (sr.bitmap);
	    w.owner[sid] = fi;
	    w.pagebm[sid] = sr.bitmap;
	    w.alloc[sid] = np;
	    if (sid < w.ownerUnverified.size ())
	      {
		w.ownerUnverified[sid] = 1;
	      }
	    f.sectorsSeen++;
	    f.allocPages += np;
	  }
      }
    publishDupStats ();
    publishIoFail (writeIoFailVol, writeIoFailErrno);
    captureRefreshSnap (anySkipped || anyIoErr);
    return true;
  }
} // namespace cub_volmap
