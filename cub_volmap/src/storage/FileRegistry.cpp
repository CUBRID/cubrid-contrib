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

#include "storage/FileRegistry.hpp"

#include <algorithm>
#include <cstdio>
#include <new>

namespace cub_volmap
{
  FileRegistry::FileRegistry ()
  {
    reserve ();
  }

  void FileRegistry::ensureIndexAllocated (Table &t)
  {
    if (t.files.capacity () < static_cast<size_t> (kMaxFiles))
      {
	t.files.reserve (static_cast<size_t> (kMaxFiles));
      }
    if (t.freeList.capacity () < static_cast<size_t> (kMaxFiles))
      {
	t.freeList.reserve (static_cast<size_t> (kMaxFiles));
      }
    if (t.index.empty ())
      {
	const size_t cap = static_cast<size_t> (kMaxFiles) * 2;
	t.index.assign (cap, 0);
	t.indexMask = cap - 1;
	t.tombstones = 0;
      }
  }

  void FileRegistry::reserve ()
  {
    ensureIndexAllocated (read_);
  }

  size_t FileRegistry::hashKey (INT16 volid, INT32 fileid) noexcept
  {
    unsigned long long h = (static_cast<unsigned long long> (static_cast<unsigned short> (volid)) << 32)
			   ^ static_cast<unsigned int> (fileid);
    h *= 0x9E3779B97F4A7C15ULL;
    return static_cast<size_t> (h >> 20);
  }

  void FileRegistry::indexPut (Table &t, int k) noexcept
  {
    const FileEntry &f = t.files[static_cast<size_t> (k)];
    size_t i = hashKey (f.vfid.volid, f.vfid.fileid) & t.indexMask;
    while (t.index[i] > 0)
      {
	i = (i + 1) & t.indexMask;
      }
    if (t.index[i] == -1 && t.tombstones > 0)
      {
	t.tombstones--;
      }
    t.index[i] = k + 1;
  }

  void FileRegistry::rebuildIndex (Table &t) noexcept
  {
    std::fill (t.index.begin (), t.index.end (), 0);
    t.tombstones = 0;
    for (size_t k = 0; k < t.files.size (); k++)
      {
	if (!t.files[k].isTombstone ())
	  {
	    indexPut (t, static_cast<int> (k));
	  }
      }
  }

  int FileRegistry::findIn (const Table &t, INT16 volid, INT32 fileid) noexcept
  {
    if (t.index.empty () || volid < 0)
      {
	return -1;
      }
    size_t i = hashKey (volid, fileid) & t.indexMask;
    while (t.index[i] != 0)
      {
	if (t.index[i] > 0)
	  {
	    const int idx = t.index[i] - 1;
	    const FileEntry &f = t.files[static_cast<size_t> (idx)];
	    if (f.vfid.volid == volid && f.vfid.fileid == fileid)
	      {
		return idx;
	      }
	  }
	i = (i + 1) & t.indexMask;
      }
    return -1;
  }

  int FileRegistry::find (INT16 volid, INT32 fileid) const noexcept
  {
    return findIn (read_, volid, fileid);
  }

  int FileRegistry::activeCount () const noexcept
  {
    const int tot = count ();
    const int dead = static_cast<int> (read_.freeList.size ());
    return (tot > dead) ? (tot - dead) : 0;
  }

  int FileRegistry::writeFind (INT16 volid, INT32 fileid) const noexcept
  {
    return findIn (*write_, volid, fileid);
  }

  int FileRegistry::writeAdd (const FILE_HEADER &fhead)
  {
    if (!write_->freeList.empty ())
      {
	const int idx = write_->freeList.back ();
	write_->freeList.pop_back ();
	FileEntry &slot = write_->files[static_cast<size_t> (idx)];
	slot.sects.clear ();
	slot.hdrLsa = 0;
	slot.allocPages = 0;
	slot.sectorsSeen = 0;
	slot.tracked = 0;
	slot.trkSeen = 0;
	slot.refreshedGen = 0;
	slot.fillFromHeader (fhead);
	indexPut (*write_, idx);
	return idx;
      }
    if (writeCount () >= kMaxFiles)
      {
	if (!write_->overflowWarned)
	  {
	    write_->overflowWarned = true;
	    if (!quiet_)
	      {
		std::fprintf (stderr,
			      "volmap: more than %d files - the rest are not shown; their sectors appear as unowned"
			      " and their pages as idle\n",
			      kMaxFiles);
	      }
	  }
	return -1;
      }
    FileEntry entry;
    entry.fillFromHeader (fhead);
    const int idx = writeCount ();
    write_->files.push_back (std::move (entry));
    indexPut (*write_, idx);
    write_->pubCount.store (writeCount (), std::memory_order_release);
    return idx;
  }

  void FileRegistry::writeInvalidate (int idx) noexcept
  {
    if (idx < 0 || idx >= writeCount ())
      {
	return;
      }
    FileEntry &f = write_->files[static_cast<size_t> (idx)];
    if (idx == write_->trackerSelf || f.isTombstone ())
      {
	f.invalidateCache ();
	return;
      }
    if (!write_->index.empty () && f.vfid.volid >= 0)
      {
	size_t i = hashKey (f.vfid.volid, f.vfid.fileid) & write_->indexMask;
	while (write_->index[i] != 0)
	  {
	    if (write_->index[i] == idx + 1)
	      {
		write_->index[i] = -1;
		write_->tombstones++;
		break;
	      }
	    i = (i + 1) & write_->indexMask;
	  }
      }
    f.invalidateCache ();
    f.vfid = VFID{-1, -1};
    write_->freeList.push_back (idx);
    if (!write_->index.empty () && write_->tombstones > write_->index.size () / 4)
      {
	rebuildIndex (*write_);
      }
  }

  void FileRegistry::copyWorkerEntry (FileEntry &dst, const FileEntry &src)
  {
    dst.vfid = src.vfid;
    dst.hdrLsa = src.hdrLsa;
    dst.sects = src.sects;
    dst.ftype = src.ftype;
    dst.classOid = src.classOid;
    dst.nPageTotal = src.nPageTotal;
    dst.nPageUser = src.nPageUser;
    dst.nPageFtab = src.nPageFtab;
    dst.nPageFree = src.nPageFree;
    dst.nSectorTotal = src.nSectorTotal;
    dst.allocPages = src.allocPages;
    dst.sectorsSeen = src.sectorsSeen;
    dst.timeCreation = src.timeCreation;
    dst.rootPage = src.rootPage;
    /* Never read src.className or src.indexName here (UI thread owns them); bump/copy descGen only. */
    dst.className.clear ();
    dst.indexName.clear ();
    dst.classNameGen = 0;
    dst.indexNameGen = 0;
    dst.descGen.v.store (src.descGen.load (std::memory_order_acquire), std::memory_order_relaxed);
    dst.tracked = src.tracked;
    dst.trkSeen = src.trkSeen;
    dst.refreshedGen = src.refreshedGen;
  }

  bool FileRegistry::prepareShadow ()
  {
    try
      {
	ensureIndexAllocated (shadow_);
	const int n = count ();
	shadow_.files.resize (static_cast<size_t> (n));
	for (int i = 0; i < n; i++)
	  {
	    copyWorkerEntry (shadow_.files[static_cast<size_t> (i)], read_.files[static_cast<size_t> (i)]);
	  }
	shadow_.index = read_.index;
	shadow_.indexMask = read_.indexMask;
	shadow_.tombstones = read_.tombstones;
	shadow_.freeList = read_.freeList;
	shadow_.trackerSelf = read_.trackerSelf;
	shadow_.overflowWarned = read_.overflowWarned;
	shadow_.pubCount.store (n, std::memory_order_relaxed);
	write_ = &shadow_;
	shadowActive_ = true;
	return true;
      }
    catch (const std::bad_alloc &)
      {
	shadowActive_ = false;
	write_ = &read_;
	return false;
      }
  }

  void FileRegistry::copyShadowToRead ()
  {
    if (!shadowActive_)
      {
	return;
      }
    const size_t n = shadow_.files.size ();
    std::vector<std::vector<SectorRef>> nextSects (n);
    for (size_t i = 0; i < n; i++)
      {
	nextSects[i] = shadow_.files[i].sects;
      }
    std::vector<int> nextFreeList = shadow_.freeList;
    read_.files.reserve (n);

    read_.files.resize (n);
    for (size_t i = 0; i < n; i++)
      {
	FileEntry &r = read_.files[i];
	const FileEntry &s = shadow_.files[i];
	const bool sameDesc = (!s.isTombstone () && r.vfid.volid == s.vfid.volid && r.vfid.fileid == s.vfid.fileid
			       && r.descGen.load (std::memory_order_relaxed)
				    == s.descGen.load (std::memory_order_relaxed));
	std::string keepClass;
	std::string keepIndex;
	unsigned keepClassGen = 0;
	unsigned keepIndexGen = 0;
	if (sameDesc)
	  {
	    keepClass = std::move (r.className);
	    keepIndex = std::move (r.indexName);
	    keepClassGen = r.classNameGen;
	    keepIndexGen = r.indexNameGen;
	  }
	r.vfid = s.vfid;
	r.hdrLsa = s.hdrLsa;
	r.sects.swap (nextSects[i]);
	r.ftype = s.ftype;
	r.classOid = s.classOid;
	r.nPageTotal = s.nPageTotal;
	r.nPageUser = s.nPageUser;
	r.nPageFtab = s.nPageFtab;
	r.nPageFree = s.nPageFree;
	r.nSectorTotal = s.nSectorTotal;
	r.allocPages = s.allocPages;
	r.sectorsSeen = s.sectorsSeen;
	r.timeCreation = s.timeCreation;
	r.rootPage = s.rootPage;
	r.className.clear ();
	r.indexName.clear ();
	r.classNameGen = 0;
	r.indexNameGen = 0;
	r.descGen.v.store (s.descGen.load (std::memory_order_acquire), std::memory_order_relaxed);
	r.tracked = s.tracked;
	r.trkSeen = s.trkSeen;
	r.refreshedGen = s.refreshedGen;
	if (sameDesc)
	  {
	    r.className = std::move (keepClass);
	    r.indexName = std::move (keepIndex);
	    r.classNameGen = keepClassGen;
	    r.indexNameGen = keepIndexGen;
	  }
      }
    std::copy (shadow_.index.begin (), shadow_.index.end (), read_.index.begin ());
    read_.indexMask = shadow_.indexMask;
    read_.tombstones = shadow_.tombstones;
    read_.freeList.swap (nextFreeList);
    read_.trackerSelf = shadow_.trackerSelf;
    read_.overflowWarned = shadow_.overflowWarned;
    read_.pubCount.store (static_cast<int> (read_.files.size ()), std::memory_order_release);
  }

  void FileRegistry::commitShadow () noexcept
  {
    if (!shadowActive_)
      {
	return;
      }
    const size_t n = std::min (read_.files.size (), shadow_.files.size ());
    for (size_t i = 0; i < n; i++)
      {
	FileEntry &r = read_.files[i];
	FileEntry &s = shadow_.files[i];
	if (!s.isTombstone () && r.vfid.volid == s.vfid.volid && r.vfid.fileid == s.vfid.fileid
	    && r.descGen.load (std::memory_order_relaxed) == s.descGen.load (std::memory_order_relaxed))
	  {
	    s.className = std::move (r.className);
	    s.indexName = std::move (r.indexName);
	    s.classNameGen = r.classNameGen;
	    s.indexNameGen = r.indexNameGen;
	  }
      }
    read_.files.swap (shadow_.files);
    read_.index.swap (shadow_.index);
    read_.freeList.swap (shadow_.freeList);
    std::swap (read_.indexMask, shadow_.indexMask);
    std::swap (read_.tombstones, shadow_.tombstones);
    std::swap (read_.trackerSelf, shadow_.trackerSelf);
    std::swap (read_.overflowWarned, shadow_.overflowWarned);
    read_.pubCount.store (static_cast<int> (read_.files.size ()), std::memory_order_release);
    shadow_.pubCount.store (static_cast<int> (shadow_.files.size ()), std::memory_order_relaxed);
    shadowActive_ = false;
    write_ = &read_;
  }
} // namespace cub_volmap
