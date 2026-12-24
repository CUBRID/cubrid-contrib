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

#ifndef CUB_VOLMAP_STORAGE_RECORD_INSPECTOR_HPP_
#define CUB_VOLMAP_STORAGE_RECORD_INSPECTOR_HPP_

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

namespace cub_volmap
{
  struct OvfChunkRef
  {
    int volid = -1;
    long pageid = -1;
    int hdrBytes = 0;
    int usedBytes = 0;
    int capBytes = 0;
  };

  struct OvfPageInfo
  {
    bool valid = false;
    bool isFirst = false;
    bool lengthKnown = false;
    int hdrBytes = kOvfRestHdrBytes;
    int usedBytes = 0;
    int capBytes = 0;
    int totalLen = -1;
    int nextVolId = -1;
    int nextPageId = -1;
    int chunkIndex = 0;
    int chainLen = 1;
    int headVolId = -1;
    long headPageId = -1;
    std::vector<OvfChunkRef> chain;
  };

  struct SlottedPageInfo
  {
    bool alloc = false;
    bool slotted = false;
    bool encrypted = false;
    bool readFailed = false;
    bool headerMismatch = false;
    bool corruptHeader = false;
    int hdrVolId = -1;
    long hdrPageId = -1;
    int ptype = 0;
    int nsl = 0;
    int corruptNsl = 0;
    bool ovf = false;
    int ovfNextPageId = -1;
    int ovfNextVolId = -1;
    int ovfLen = -1;
    OvfPageInfo ovfInfo;
  };

  struct ChainWalkResult
  {
    INT16 volid = -1;
    std::vector<uint64_t> jumpBitmap;
    std::string summary;
    bool truncated = false;

    bool activeFor (INT16 vid) const noexcept { return volid >= 0 && volid == vid; }
    void clear () noexcept
    {
      volid = -1;
      jumpBitmap.clear ();
      summary.clear ();
      truncated = false;
    }
  };

  enum class HeapSlotKind
  {
    UserRecord = 0,
    HeapChain,
    HeapHdrStats,
    BestspaceMap
  };

  /* Offline reader for CUBRID class names, index names, overflow owners, slotted pages,
   * volume headers, and logical heap page chains (zero server contact). */
  class RecordInspector
  {
    public:
      RecordInspector (VolumeRepository &vols, FileRegistry &files);

      static bool isHeapBestspaceMapPage (const Volume &vol, const char *iopage) noexcept;
      static HeapSlotKind classifyHeapSlot (const Volume &vol, const char *iopage, int slotid) noexcept;

      const std::string &resolveClassName (FileEntry &f);
      const std::string &resolveIndexName (FileEntry &f);
      int findOverflowOwnerFile (int ovfIdx, unsigned refreshGen);

      std::string fileLabel (int fileIdx);
      std::string fileIdentityLine (const Volume &vol, long sect, int trackerState, bool ascii = false);
      bool isOosHeaderPage (const Volume &vol, long page) const noexcept;

      SlottedPageInfo probeSlotDir (const Volume &vol, long pg, const char *iopage) const;
      OvfPageInfo inspectOvfPage (const Volume &vol, long pg, const char *iopage, bool withChain = false) const;
      void invalidateOvfCache () noexcept;
      void countPageDeadStats (const Volume &vol, const char *iopage, long &delOut, long &deadOut) const;

      void peekPage (Volume &vol, long pageid, std::string &summaryOut, bool &isFtabOut,
		     const char *preReadPage = nullptr);
      std::string describeVolumeHeader (Volume &vol, const char *preReadPage = nullptr);
      std::string describeSlot (Volume &vol, long page, long slotid, const char *preReadPage = nullptr);
      std::string describeSlotShort (Volume &vol, long page, long slotid, const char *preReadPage = nullptr);
      std::string describeCell (Volume &vol, long perPages, char state, int owner, long p0, long allocPages,
				const BufferPoolSnapshot &bufmap, bool langKo, int scanPct, unsigned refreshGen,
				bool ascii = false, int trackerState = 1, long sweepLeft = 0,
				const char *preReadPage = nullptr);

      ChainWalkResult walkLogicalHeapChain (FileEntry &heapFile, Volume &displayVol);

    private:
      struct OvfNode
      {
	int volid = -1;
	long pageid = -1;
	int nextVolId = -1;
	int nextPageId = -1;
	int firstLen = -1;
	int userSize = 0;
      };

      struct OvfFileCache
      {
	int fileIdx = -1;
	bool complete = false;
	std::unordered_map<uint64_t, OvfNode> nodes;
	std::unordered_map<uint64_t, uint64_t> prevOf;
      };

      int fetchClassRecord (OID oid, char *buf, int bufsz);
      void ensureOvfFileCache (int fileIdx) const;

      VolumeRepository &vols_;
      FileRegistry &files_;

      /* Memoized overflow-owner lookup keyed by refresh generation. */
      std::unordered_map<int, int> memoOvfOwner_;
      int memoNFiles_ = -1;
      unsigned memoGen_ = 0;

      /* Lazily populated per-file PAGE_OVERFLOW chain link cache. */
      mutable OvfFileCache ovfCache_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_RECORD_INSPECTOR_HPP_
