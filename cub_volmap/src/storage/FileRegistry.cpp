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

  void FileRegistry::markDirty (int idx) noexcept
  {
    if (!shadowActive_ || write_ != &shadow_ || idx < 0)
      {
	return;
      }
    const size_t uidx = static_cast<size_t> (idx);
    if (uidx >= dirtyMarks_.size () || dirtyMarks_[uidx] != 0)
      {
	return;
      }
    dirtyMarks_[uidx] = 1;
    if (dirtyIndices_.size () < dirtyIndices_.capacity ())
      {
	dirtyIndices_.push_back (idx);
      }
    else
      {
	indexRebuilt_ = true;
      }
  }

  void FileRegistry::markIndexSlotDirty (size_t slot) noexcept
  {
    if (!shadowActive_ || write_ != &shadow_ || indexRebuilt_)
      {
	return;
      }
    if (dirtyIndexSlots_.size () < dirtyIndexSlots_.capacity ())
      {
	dirtyIndexSlots_.push_back (slot);
      }
    else
      {
	indexRebuilt_ = true;
      }
  }

  void FileRegistry::clearDirtyTracking () noexcept
  {
    std::fill (dirtyMarks_.begin (), dirtyMarks_.end (), 0);
    dirtyIndices_.clear ();
    dirtyIndexSlots_.clear ();
    indexRebuilt_ = false;
    freeListDirty_ = false;
  }

  void FileRegistry::indexPut (Table &t, int k, FileRegistry *track) noexcept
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
    if (track != nullptr)
      {
	track->markIndexSlotDirty (i);
      }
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
	if (write_ == &shadow_)
	  {
	    freeListDirty_ = true;
	  }
	FileEntry &slot = write_->files[static_cast<size_t> (idx)];
	slot.sects.clear ();
	slot.hdrLsa = 0;
	slot.allocPages = 0;
	slot.sectorsSeen = 0;
	slot.tracked = 0;
	slot.trkSeen = 0;
	slot.refreshedGen = 0;
	slot.fillFromHeader (fhead);
	indexPut (*write_, idx, (write_ == &shadow_) ? this : nullptr);
	markDirty (idx);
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
    indexPut (*write_, idx, (write_ == &shadow_) ? this : nullptr);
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
	markDirty (idx);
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
		markIndexSlotDirty (i);
		break;
	      }
	    i = (i + 1) & write_->indexMask;
	  }
      }
    f.invalidateCache ();
    f.vfid = VFID{-1, -1};
    write_->freeList.push_back (idx);
    if (write_ == &shadow_)
      {
	freeListDirty_ = true;
      }
    markDirty (idx);
    if (!write_->index.empty () && write_->tombstones > write_->index.size () / 4)
      {
	rebuildIndex (*write_);
	if (write_ == &shadow_)
	  {
	    indexRebuilt_ = true;
	  }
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
	dirtyMarks_.assign (static_cast<size_t> (kMaxFiles), 0);
	dirtyIndices_.reserve (static_cast<size_t> (kMaxFiles));
	dirtyIndexSlots_.reserve (static_cast<size_t> (kMaxFiles) * 2);
	dirtyIndices_.clear ();
	dirtyIndexSlots_.clear ();
	indexRebuilt_ = false;
	freeListDirty_ = false;
	write_ = &shadow_;
	shadowActive_ = true;
	return true;
      }
    catch (const std::bad_alloc &)
      {
	shadowActive_ = false;
	write_ = &read_;
	clearDirtyTracking ();
	return false;
      }
  }

  void FileRegistry::copyShadowToRead ()
  {
    if (!shadowActive_)
      {
	return;
      }
    const size_t oldN = read_.files.size ();
    const size_t n = shadow_.files.size ();
    auto sectsEqual = [] (const std::vector<SectorRef> &a, const std::vector<SectorRef> &b) noexcept -> bool {
      if (a.size () != b.size ())
	{
	  return false;
	}
      for (size_t k = 0; k < a.size (); k++)
	{
	  if (a[k].volid != b[k].volid || a[k].sectid != b[k].sectid || a[k].bitmap != b[k].bitmap)
	    {
	      return false;
	    }
	}
      return true;
    };

    /* Collect unique indices to copy: explicitly dirtied slots + any newly appended slots. */
    std::vector<size_t> work;
    work.reserve (dirtyIndices_.size () + ((n > oldN) ? (n - oldN) : 0));
    for (int idx : dirtyIndices_)
      {
	if (idx >= 0 && static_cast<size_t> (idx) < oldN)
	  {
	    work.push_back (static_cast<size_t> (idx));
	  }
      }
    for (size_t i = oldN; i < n; i++)
      {
	work.push_back (i);
      }

    /* Pre-allocate changed sector lists and optional freeList/index before mutating read_. */
    std::vector<std::vector<SectorRef>> nextSects (work.size ());
    std::vector<unsigned char> sectsCopied (work.size (), 0);
    for (size_t wi = 0; wi < work.size (); wi++)
      {
	const size_t i = work[wi];
	const auto &ss = shadow_.files[i].sects;
	if (i >= oldN || !sectsEqual (read_.files[i].sects, ss))
	  {
	    nextSects[wi] = ss;
	    sectsCopied[wi] = 1;
	  }
      }
    std::vector<int> nextFreeList;
    if (freeListDirty_)
      {
	nextFreeList = shadow_.freeList;
      }

    size_t copiedBytes = 0;
    read_.files.reserve (n);
    read_.files.resize (n);
    for (size_t wi = 0; wi < work.size (); wi++)
      {
	const size_t i = work[wi];
	FileEntry &r = read_.files[i];
	const FileEntry &s = shadow_.files[i];
	const bool sameDesc = (i < oldN && !s.isTombstone () && r.vfid.volid == s.vfid.volid
			       && r.vfid.fileid == s.vfid.fileid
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
	if (sectsCopied[wi])
	  {
	    r.sects.swap (nextSects[wi]);
	    copiedBytes += r.sects.size () * sizeof (SectorRef);
	  }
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
	copiedBytes += sizeof (FileEntry);
      }

    if (indexRebuilt_)
      {
	std::copy (shadow_.index.begin (), shadow_.index.end (), read_.index.begin ());
	copiedBytes += shadow_.index.size () * sizeof (int);
      }
    else
      {
	for (size_t slot : dirtyIndexSlots_)
	  {
	    if (slot < read_.index.size () && slot < shadow_.index.size ())
	      {
		read_.index[slot] = shadow_.index[slot];
		copiedBytes += sizeof (int);
	      }
	  }
      }
    read_.indexMask = shadow_.indexMask;
    read_.tombstones = shadow_.tombstones;
    if (freeListDirty_)
      {
	copiedBytes += nextFreeList.size () * sizeof (int);
	read_.freeList.swap (nextFreeList);
      }
    read_.trackerSelf = shadow_.trackerSelf;
    read_.overflowWarned = shadow_.overflowWarned;
    read_.pubCount.store (static_cast<int> (read_.files.size ()), std::memory_order_release);
    lastCopyShadowBytes_ = copiedBytes;
    clearDirtyTracking ();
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
    clearDirtyTracking ();
  }
} // namespace cub_volmap
