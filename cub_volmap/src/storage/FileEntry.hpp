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

#ifndef CUB_VOLMAP_STORAGE_FILE_ENTRY_HPP_
#define CUB_VOLMAP_STORAGE_FILE_ENTRY_HPP_

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "ondisk/CubridHeaders.hpp"

namespace cub_volmap
{
  /* Movable atomic generation counter so FileEntry stays vector-movable while workers bump descriptors. */
  struct AtomicGen
  {
    std::atomic<unsigned> v{0};
    AtomicGen () = default;
    AtomicGen (const AtomicGen &o) noexcept : v (o.v.load (std::memory_order_relaxed)) {}
    AtomicGen &operator= (const AtomicGen &o) noexcept
    {
      v.store (o.v.load (std::memory_order_relaxed), std::memory_order_relaxed);
      return *this;
    }
    AtomicGen (AtomicGen &&o) noexcept : v (o.v.load (std::memory_order_relaxed)) {}
    AtomicGen &operator= (AtomicGen &&o) noexcept
    {
      v.store (o.v.load (std::memory_order_relaxed), std::memory_order_relaxed);
      return *this;
    }
    unsigned load (std::memory_order m = std::memory_order_acquire) const noexcept { return v.load (m); }
    void bump () noexcept { v.fetch_add (1, std::memory_order_release); }
  };

  struct SectorRef
  {
    INT16 volid = 0;
    INT32 sectid = 0;
    uint64_t bitmap = 0;
  };

  /* Represents one discovered CUBRID storage file and its cached sector list. */
  struct FileEntry
  {
    VFID vfid{-1, -1};
    uint64_t hdrLsa = 0;
    std::vector<SectorRef> sects;

    FILE_TYPE ftype = FILE_UNKNOWN_TYPE;
    OID classOid{-1, -1, -1};

    int nPageTotal = 0;
    int nPageUser = 0;
    int nPageFtab = 0;
    int nPageFree = 0;
    int nSectorTotal = 0;

    int64_t allocPages = 0;
    int sectorsSeen = 0;
    int64_t timeCreation = 0;
    PAGEID rootPage = -1;

    std::string className; // "" = unresolved, "?" = failed (UI thread only)
    std::string indexName; // "" = unresolved, "?" = failed (UI thread only)
    unsigned classNameGen = 0; // UI thread only
    unsigned indexNameGen = 0; // UI thread only
    AtomicGen descGen;

    signed char tracked = 0; // 1 = in tracker, 2 = marked deleted, 0 = probed only
    unsigned trkSeen = 0;
    unsigned refreshedGen = 0; // write-side guard against double-processing newly reused slots

    bool isTombstone () const noexcept { return vfid.volid < 0; }
    static OID extractClassOid (const FILE_HEADER &fhead) noexcept;
    void fillFromHeader (const FILE_HEADER &fhead);
    void invalidateCache () noexcept;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_FILE_ENTRY_HPP_
