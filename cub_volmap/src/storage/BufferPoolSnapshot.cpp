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

#include "storage/BufferPoolSnapshot.hpp"
#include "core/FormatUtil.hpp"
#include "storage/VolumeRepository.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/stat.h>

namespace cub_volmap
{
  void BufferPoolSnapshot::clearSnapshot (VolumeRepository &vols) noexcept
  {
    loaded_ = false;
    recs_.clear ();
    for (int vi = 0; vi < vols.count (); vi++)
      {
	vols.at (vi).bufmap () = VolumeBufmapData{};
      }
  }

  void BufferPoolSnapshot::configure (std::string path, std::string dbName)
  {
    path_ = std::move (path);
    dbName_ = std::move (dbName);
    enabled_ = !path_.empty ();
  }

  const BufmapRecord *BufferPoolSnapshot::find (INT16 volid, PAGEID pageid) const noexcept
  {
    if (!loaded_ || recs_.empty ())
      {
	return nullptr;
      }
    auto it = std::lower_bound (
      recs_.begin (), recs_.end (), std::pair<INT16, PAGEID>{volid, pageid},
      [] (const BufmapRecord &r, const std::pair<INT16, PAGEID> &key) {
	return (r.volid != key.first) ? (r.volid < key.first) : (r.pageid < key.second);
      });
    if (it != recs_.end () && it->volid == volid && it->pageid == pageid)
      {
	return &(*it);
      }
    return nullptr;
  }

  bool BufferPoolSnapshot::load (VolumeRepository &vols)
  {
    struct SnapshotHeader
    {
      char magic[8];
      UINT32 version, reclen;
      INT64 tsSec, tsNsec;
      INT32 nbuf, nrec, dirty, pagesize;
      UINT64 logAppend, logNxio, logEof, oldestDirty;
      char db[32];
    } h;

    lastLoadOom_ = false;
    auto clearLoaded = [&] () { clearSnapshot (vols); };
    if (path_.empty ())
      {
	snapshotDb_.clear ();
	clearLoaded ();
	return false;
      }
    FILE *fp = std::fopen (path_.c_str (), "rb");
    if (fp == nullptr)
      {
	snapshotDb_.clear ();
	clearLoaded ();
	return false;
      }
    struct stat fst{};
    const bool haveStat = (fstat (fileno (fp), &fst) == 0);
    if (!haveStat || !S_ISREG (fst.st_mode))
      {
	std::fclose (fp);
	snapshotDb_.clear ();
	clearLoaded ();
	return false;
      }
    auto recordStat = [&] () {
      if (haveStat)
	{
	  mtim_ = fst.st_mtim;
	  fileSize_ = fst.st_size;
	  fileIno_ = fst.st_ino;
	  hasAttemptMtime_ = true;
	}
    };

    if (std::fread (&h, sizeof (h), 1, fp) != 1)
      {
	std::fclose (fp);
	snapshotDb_.clear ();
	clearLoaded ();
	return false;
      }
    if (std::memcmp (h.magic, "CBCBMAP1", 8) != 0 || h.version != 1 || h.reclen != sizeof (BufmapRecord)
	|| h.nrec < 0 || h.nrec > (1 << 26) || h.nbuf < 0 || h.dirty < 0 || h.pagesize < 0 || h.tsSec < 0)
      {
	std::fclose (fp);
	snapshotDb_.clear ();
	clearLoaded ();
	recordStat ();
	return false;
      }

    char dbNameBuf[33];
    std::memcpy (dbNameBuf, h.db, 32);
    dbNameBuf[32] = '\0';

    if (dbNameBuf[0] != '\0' && !dbName_.empty () && std::strncmp (dbNameBuf, dbName_.c_str (), 31) != 0)
      {
	std::fclose (fp);
	snapshotDb_ = dbNameBuf;
	clearLoaded ();
	recordStat ();
	return false;
      }

    if (haveStat && S_ISREG (fst.st_mode))
      {
	const uint64_t needBytes = static_cast<uint64_t> (sizeof (h))
				   + static_cast<uint64_t> (h.nrec) * static_cast<uint64_t> (sizeof (BufmapRecord));
	if (fst.st_size < 0 || needBytes > static_cast<uint64_t> (fst.st_size))
	  {
	    std::fclose (fp);
	    snapshotDb_.clear ();
	    clearLoaded ();
	    return false;
	  }
      }

    std::vector<BufmapRecord> recs;
    try
      {
	recs.resize (static_cast<size_t> (h.nrec));
      }
    catch (const std::bad_alloc &)
      {
	std::fclose (fp);
	snapshotDb_.clear ();
	clearLoaded ();
	lastLoadOom_ = true;
	return false;
      }
    if (h.nrec > 0 && std::fread (recs.data (), sizeof (BufmapRecord), static_cast<size_t> (h.nrec), fp)
			!= static_cast<size_t> (h.nrec))
      {
	std::fclose (fp);
	snapshotDb_.clear ();
	clearLoaded ();
	return false;
      }
    (void) posix_fadvise (fileno (fp), 0, 0, POSIX_FADV_DONTNEED);
    std::fclose (fp);

    std::sort (recs.begin (), recs.end (), [] (const BufmapRecord &a, const BufmapRecord &b) {
      return (a.volid != b.volid) ? (a.volid < b.volid) : (a.pageid < b.pageid);
    });
    if (!recs.empty ())
      {
	size_t dst = 0;
	for (size_t i = 1; i < recs.size (); i++)
	  {
	    if (recs[i].volid == recs[dst].volid && recs[i].pageid == recs[dst].pageid)
	      {
		recs[dst].flags |= recs[i].flags;
	      }
	    else
	      {
		recs[++dst] = recs[i];
	      }
	  }
	recs.resize (dst + 1);
      }

    recs_ = std::move (recs);
    nbuf_ = h.nbuf;
    dirty_ = h.dirty;
    ts_ = h.tsSec;
    logAppend_ = h.logAppend;
    logNxio_ = h.logNxio;
    logEof_ = h.logEof;
    oldest_ = h.oldestDirty;
    snapshotDb_ = dbNameBuf;

    if (!applyToVolumes (vols))
      {
	snapshotDb_.clear ();
	clearLoaded ();
	lastLoadOom_ = true;
	return false;
      }

    loaded_ = true;
    recordStat ();
    if (!haveStat)
      {
	struct stat st{};
	if (stat (path_.c_str (), &st) == 0)
	  {
	    mtim_ = st.st_mtim;
	    fileSize_ = st.st_size;
	    fileIno_ = st.st_ino;
	    hasAttemptMtime_ = true;
	  }
      }
    return true;
  }

  bool BufferPoolSnapshot::applyToVolumes (VolumeRepository &vols)
  {
    try
      {
	for (int vi = 0; vi < vols.count (); vi++)
	  {
	    Volume &vol = vols.at (vi);
	    const size_t npages = static_cast<size_t> (vol.totalPages ());
	    auto &bm = vol.bufmap ();
	    bm.bufpg.assign (npages, 0);
	    bm.bufPrefix.resize (npages + 1);
	    bm.dirtyPrefix.resize (npages + 1);
	    bm.total = bm.dirty = bm.flushing = bm.freed = 0;
	  }
      }
    catch (const std::bad_alloc &)
      {
	for (int vi = 0; vi < vols.count (); vi++)
	  {
	    vols.at (vi).bufmap () = VolumeBufmapData{};
	  }
	return false;
      }

    for (size_t i = 0; i < recs_.size ();)
      {
	const BufmapRecord &r = recs_[i];
	uint32_t mergedFlags = r.flags;
	size_t j = i + 1;
	while (j < recs_.size () && recs_[j].volid == r.volid && recs_[j].pageid == r.pageid)
	  {
	    mergedFlags |= recs_[j].flags;
	    j++;
	  }
	Volume *vol = vols.findByVolId (r.volid);
	if (vol != nullptr && r.pageid >= 0)
	  {
	    auto &bm = vol->bufmap ();
	    if (static_cast<size_t> (r.pageid) < bm.bufpg.size ())
	      {
		bm.bufpg[static_cast<size_t> (r.pageid)] = (mergedFlags & kBufrecUnflushed) ? 2 : 1;
		if ((mergedFlags & kBufrecFlushing) != 0)
		  {
		    bm.flushing++;
		  }
	      }
	  }
	i = j;
      }

    for (int vi = 0; vi < vols.count (); vi++)
      {
	Volume &vol = vols.at (vi);
	auto &bm = vol.bufmap ();
	const size_t npages = bm.bufpg.size ();
	unsigned int acc = 0, dacc = 0;
	bm.bufPrefix[0] = 0;
	bm.dirtyPrefix[0] = 0;
	for (size_t p = 0; p < npages; p++)
	  {
	    acc += (bm.bufpg[p] != 0) ? 1u : 0u;
	    dacc += (bm.bufpg[p] == 2) ? 1u : 0u;
	    bm.bufPrefix[p + 1] = acc;
	    bm.dirtyPrefix[p + 1] = dacc;
	  }
	bm.total = acc;
	bm.dirty = dacc;
	bm.freed = 0;
      }
    recomputeFreed (vols);
    return true;
  }

  void BufferPoolSnapshot::recomputeFreed (VolumeRepository &vols)
  {
    for (int vi = 0; vi < vols.count (); vi++)
      {
	Volume &vol = vols.at (vi);
	auto &bm = vol.bufmap ();
	if (!bm.available ())
	  {
	    continue;
	  }
	bm.freed = 0;
	const auto &pagebm = vol.read ().pagebm;
	if (pagebm.empty ())
	  {
	    continue;
	  }
	const size_t npages = bm.bufpg.size ();
	for (size_t p = 0; p < npages; p++)
	  {
	    if (bm.bufpg[p] != 0 && static_cast<long> (p) > static_cast<long> (vol.sysLastPage ())
		&& ((pagebm[p / kSectNPages] & (static_cast<uint64_t> (1) << (p % kSectNPages))) == 0))
	      {
		bm.freed++;
	      }
	  }
      }
  }

  bool BufferPoolSnapshot::syncWithVolumes (VolumeRepository &vols)
  {
    if (!loaded_)
      {
	return false;
      }
    if (remapIfNeeded (vols))
      {
	return true;
      }
    recomputeFreed (vols);
    return true;
  }

  bool BufferPoolSnapshot::remapIfNeeded (VolumeRepository &vols)
  {
    if (!loaded_)
      {
	return false;
      }
    for (int vi = 0; vi < vols.count (); vi++)
      {
	const Volume &vol = vols.at (vi);
	if (!vol.bufmap ().available () || vol.bufmap ().bufpg.size () != static_cast<size_t> (vol.totalPages ()))
	  {
	    return applyToVolumes (vols);
	  }
      }
    return false;
  }

  bool BufferPoolSnapshot::reloadIfChanged (VolumeRepository &vols)
  {
    if (path_.empty ())
      {
	return false;
      }
    struct stat st;
    if (stat (path_.c_str (), &st) != 0)
      {
	if (errno == ENOENT && (loaded_ || !recs_.empty () || !snapshotDb_.empty () || hasAttemptMtime_ || lastLoadOom_))
	  {
	    snapshotDb_.clear ();
	    clearSnapshot (vols);
	    lastLoadOom_ = false;
	    mtim_ = {};
	    fileSize_ = -1;
	    fileIno_ = 0;
	    hasAttemptMtime_ = false;
	    return true;
	  }
	return false;
      }
    if (hasAttemptMtime_ && st.st_mtim.tv_sec == mtim_.tv_sec && st.st_mtim.tv_nsec == mtim_.tv_nsec
	&& st.st_size == fileSize_ && st.st_ino == fileIno_)
      {
	return remapIfNeeded (vols);
      }
    return load (vols);
  }

  std::string BufferPoolSnapshot::summary () const
  {
    if (!loaded_)
      {
	if (lastLoadOom_)
	  {
	    return "bufmap: out of memory";
	  }
	if (!snapshotDb_.empty ())
	  {
	    return "bufmap: snapshot is for db '" + snapshotDb_ + "', not this database - ignored";
	  }
	return "bufmap: " + path_ + " not readable (run cub_top --bcb-dump FILE)";
      }
    char ts[32] = "?";
    const time_t t = static_cast<time_t> (ts_);
    struct tm tmv;
    if (t > 0 && localtime_r (&t, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%H:%M:%S", &tmv);
      }
    char buf[256];
    std::snprintf (buf, sizeof (buf),
		   "buffer pool @%s: %ld/%ld pages resident, %ld unflushed | log append %s flushed %s | oldest dirty LSA %s",
		   ts, numRecords (), nbuf_, dirty_, LsaUtil::toString (logAppend_).c_str (),
		   LsaUtil::toString (logNxio_).c_str (), LsaUtil::toString (oldest_).c_str ());
    return buf;
  }
} // namespace cub_volmap
