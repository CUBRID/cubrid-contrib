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

#include "storage/FileEntry.hpp"

namespace cub_volmap
{
  OID FileEntry::extractClassOid (const FILE_HEADER &fhead) noexcept
  {
    OID oid{-1, -1, -1};
    switch (readRawFileType (fhead))
      {
      case FILE_HEAP:
      case FILE_HEAP_REUSE_SLOTS:
	oid = fhead.descriptor.heap.class_oid;
	break;
      case FILE_MULTIPAGE_OBJECT_HEAP:
	oid = fhead.descriptor.heap_overflow.class_oid;
	break;
      case FILE_OOS:
	oid = fhead.descriptor.heap_oos.class_oid;
	break;
      case FILE_BTREE:
	oid = fhead.descriptor.btree.class_oid;
	break;
      case FILE_BTREE_OVERFLOW_KEY:
	oid = fhead.descriptor.btree_key_overflow.class_oid;
	break;
      case FILE_EXTENDIBLE_HASH:
      case FILE_EXTENDIBLE_HASH_DIRECTORY:
	oid = fhead.descriptor.ehash.class_oid;
	break;
      default:
	OID_SET_NULL (&oid);
	break;
      }
    return oid;
  }

  void FileEntry::fillFromHeader (const FILE_HEADER &fhead)
  {
    vfid = fhead.self;
    const INT32 rawType = readRawFileType (fhead);
    ftype = (rawType >= static_cast<INT32> (FILE_TRACKER) && rawType < static_cast<INT32> (FILE_LAST))
	      ? static_cast<FILE_TYPE> (rawType) : FILE_UNKNOWN_TYPE;
    timeCreation = fhead.time_creation;
    rootPage = fhead.vpid_sticky_first.pageid;
    nPageTotal = fhead.n_page_total;
    nPageUser = fhead.n_page_user;
    nPageFtab = fhead.n_page_ftab;
    nPageFree = fhead.n_page_free;
    nSectorTotal = fhead.n_sector_total;
    classOid = extractClassOid (fhead);
    descGen.bump ();
  }

  void FileEntry::invalidateCache () noexcept
  {
    sectorsSeen = 0;
    sects.clear ();
    hdrLsa = 0;
    allocPages = 0;
    nPageTotal = 0;
    nPageUser = 0;
    nPageFtab = 0;
    nPageFree = 0;
    nSectorTotal = 0;
    tracked = 0;
    trkSeen = 0;
    classOid = OID{-1, -1, -1};
    ftype = FILE_UNKNOWN_TYPE;
    descGen.bump ();
  }
} // namespace cub_volmap
