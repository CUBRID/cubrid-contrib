#!/bin/sh
#
# Copyright 2016 CUBRID Corporation
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
#
# check-heap-slots.sh - verify PAGE_HEAP slot 0 (HEAP_CHAIN/HEAP_HDR_STATS) and
#                       storage_format == 2 bestspace map slot 1 handling in
#                       countPageDeadStats() (P1-2), describeSlot*(), and
#                       hasOosStorageFormat() gating for [OOS] (P1-3).
#
# Usage: sh tools/check-heap-slots.sh [db-vinf ...]
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-heapslots.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/test_heap_slots.cpp" <<'EOF'
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(c)                                                                               \
  do                                                                                           \
    {                                                                                          \
      if (!(c))                                                                                \
	{                                                                                      \
	  std::fprintf (stderr, "CHECK FAILED line %d: %s\n", __LINE__, #c);                   \
	  return 1;                                                                            \
	}                                                                                      \
    }                                                                                          \
  while (0)

static constexpr int kPgSz = 16384;

static void writeSynthVol (const std::string &path, int storageFmt)
{
  const int prv = userAreaOffset ();
  std::vector<char> p0 (kPgSz, 0), p1 (kPgSz, 0);
  auto *vh = reinterpret_cast<DISK_VOLUME_HEADER *> (p0.data () + prv);
  std::memcpy (vh->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
  vh->iopagesize = kPgSz;
  vh->volid = 0;
  vh->purpose = DB_PERMANENT_DATA_PURPOSE;
  vh->type = static_cast<DB_VOLTYPE> (0);
  vh->sect_npgs = kSectNPages;
  vh->nsect_total = 3;
  vh->stab_npages = 1;
  vh->stab_first_page = 1;
  vh->sys_lastpage = 1;
  vh->storage_format = storageFmt;
  vh->boot_hfid = {{-1, -1}, -1};
  vh->next_volid = -1;
  vh->offset_to_vol_fullname = 0;
  std::memcpy (vh->var_fields, path.c_str (), path.size () + 1);
  vh->offset_to_next_vol_fullname = static_cast<INT16> (path.size () + 1);
  vh->offset_to_vol_remarks = static_cast<INT16> (path.size () + 1);

  auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (p1.data ());
  pr1->pageid = 1;
  pr1->volid = 0;
  pr1->ptype = PAGE_VOLBITMAP;
  p1[prv] = 0x03;

  int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
  if (fd >= 0)
    {
      (void) ::ftruncate (fd, static_cast<off_t> (3) * kSectNPages * kPgSz);
      (void) ::pwrite (fd, p0.data (), kPgSz, 0);
      (void) ::pwrite (fd, p1.data (), kPgSz, kPgSz);
      ::close (fd);
    }
}

static void makeHeapPage (std::vector<char> &pg, const Volume &vol, PAGEID pid, int32_t classPageId,
			  int slot0Len, int32_t chainFlags, int numSlots)
{
  const int prv = userAreaOffset ();
  pg.assign (kPgSz, 0);
  auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (pg.data ());
  pr->pageid = pid;
  pr->volid = vol.volId ();
  pr->ptype = PAGE_HEAP;
  auto *sp = reinterpret_cast<SPAGE_HEADER *> (pg.data () + prv);
  sp->num_slots = numSlots;
  sp->num_records = numSlots;
  sp->anchor_type = 0;
  sp->offset_to_free_area = 512;
  auto *sl0 = reinterpret_cast<SPAGE_SLOT *> (pg.data () + prv + vol.userSize () - sizeof (SPAGE_SLOT));
  sl0->offset_to_record = sizeof (SPAGE_HEADER);
  sl0->record_length = slot0Len;
  sl0->record_type = REC_HOME;
  std::memcpy (pg.data () + prv + sl0->offset_to_record, &classPageId, 4);
  if (slot0Len == static_cast<int> (sizeof (HEAP_CHAIN)))
    {
      std::memcpy (pg.data () + prv + sl0->offset_to_record + offsetof (HEAP_CHAIN, flags), &chainFlags, 4);
    }
}

static void putSlot (std::vector<char> &pg, const Volume &vol, int slotid, int off, int len, int rtype,
		     uint32_t firstWordLe)
{
  const int prv = userAreaOffset ();
  auto *sl = reinterpret_cast<SPAGE_SLOT *> (pg.data () + prv + vol.userSize () - sizeof (SPAGE_SLOT)) - slotid;
  sl->offset_to_record = off;
  sl->record_length = len;
  sl->record_type = rtype;
  if (off > 0 && len >= 4)
    {
      std::memcpy (pg.data () + prv + off, &firstWordLe, 4);
    }
}

static void writePage (const std::string &path, PAGEID pid, const std::vector<char> &pg)
{
  int fd = ::open (path.c_str (), O_RDWR);
  if (fd >= 0)
    {
      (void) ::pwrite (fd, pg.data (), pg.size (), static_cast<off_t> (pid) * kPgSz);
      ::close (fd);
    }
}

static long oldCountDead (const Volume &vol, const char *iopage)
{
  const int prv = userAreaOffset ();
  const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
  if ((pr->pflag & 0x3) != 0)
    {
      return 0;
    }
  const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage + prv);
  if (sp->num_slots < 0 || sp->num_slots > vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
    {
      return 0;
    }
  long dead = 0;
  for (int i = 0; i < sp->num_slots; i++)
    {
      const auto *sl = reinterpret_cast<const SPAGE_SLOT *> (iopage + prv + vol.userSize () - sizeof (SPAGE_SLOT)) - i;
      if (sl->record_type != REC_MARKDELETED && sl->record_type != REC_DELETED_WILL_REUSE
	  && sl->offset_to_record != 0 && pr->ptype == PAGE_HEAP
	  && (sl->record_type == REC_HOME || sl->record_type == REC_NEWHOME)
	  && sl->record_length >= 8 && static_cast<int> (sl->offset_to_record) + 4 <= vol.userSize ())
	{
	  unsigned int w = 0;
	  std::memcpy (&w, iopage + prv + sl->offset_to_record, sizeof (w));
	  if ((__builtin_bswap32 (w) >> 24) & 0x02)
	    {
	      dead++;
	    }
	}
    }
  return dead;
}

int main (int argc, char **argv)
{
  const std::string v0 = std::string (argv[1]) + "/v0";
  writeSynthVol (v0, 1);
  Options opts;
  opts.dbArg = v0;
  opts.noTracker = true;
  VolumeRepository vols;
  CHECK (vols.resolveAndOpen (opts));
  FileRegistry files;
  RecordInspector ri (vols, files);
  const Volume &vol = vols.at (0);

  // 1. HEAP_CHAIN slot 0 with class_oid.pageid = 0x0A, 0 user records -> del=0, dead=0.
  std::vector<char> pg;
  makeHeapPage (pg, vol, 65, 0x0A, static_cast<int> (sizeof (HEAP_CHAIN)), 0, 1);
  long del = 0, dead = 0;
  ri.countPageDeadStats (vol, pg.data (), del, dead);
  CHECK (del == 0 && dead == 0);
  CHECK (RecordInspector::classifyHeapSlot (vol, pg.data (), 0) == HeapSlotKind::HeapChain);

  // 2. HEAP_HDR_STATS slot 0 (176B post-CBRD-27761) with class_oid.pageid = 0x0A + 1 dead user record + 1 deleted slot.
  makeHeapPage (pg, vol, 66, 0x0A, 176, 0, 3);
  const uint32_t deadWordBe = 0x02000000u; // big-endian byte0 = 0x02 (OR_MVCC_FLAG_VALID_DELID)
  putSlot (pg, vol, 1, 300, 16, REC_HOME, __builtin_bswap32 (deadWordBe));
  putSlot (pg, vol, 2, 340, 16, REC_MARKDELETED, 0);
  del = dead = 0;
  ri.countPageDeadStats (vol, pg.data (), del, dead);
  CHECK (del == 1 && dead == 1);
  CHECK (RecordInspector::classifyHeapSlot (vol, pg.data (), 0) == HeapSlotKind::HeapHdrStats);

  // 3. Post-CBRD-27761 synthetic bestspace map page (HEAP_PAGE_FLAG_BESTSPACE + slot 1 "BMAP" magic) -> del=0, dead=0.
  makeHeapPage (pg, vol, 67, 0x0A, static_cast<int> (sizeof (HEAP_CHAIN)), HEAP_PAGE_FLAG_BESTSPACE, 2);
  putSlot (pg, vol, 1, 100, 64, REC_HOME, 0x50414D42u);
  del = dead = 0;
  ri.countPageDeadStats (vol, pg.data (), del, dead);
  CHECK (del == 0 && dead == 0);
  CHECK (RecordInspector::isHeapBestspaceMapPage (vol, pg.data ()));
  CHECK (RecordInspector::classifyHeapSlot (vol, pg.data (), 1) == HeapSlotKind::BestspaceMap);

  // 4. Pre-CBRD-27761 synthetic bestspace map page (HEAP_PAGE_FLAG_BESTSPACE without "BMAP" magic, dead-bit-like byte 0x02).
  makeHeapPage (pg, vol, 68, 0x0A, static_cast<int> (sizeof (HEAP_CHAIN)), HEAP_PAGE_FLAG_BESTSPACE, 2);
  putSlot (pg, vol, 1, 100, 64, REC_HOME, __builtin_bswap32 (deadWordBe));
  del = dead = 0;
  ri.countPageDeadStats (vol, pg.data (), del, dead);
  CHECK (del == 0 && dead == 0);
  CHECK (RecordInspector::isHeapBestspaceMapPage (vol, pg.data ()));
  CHECK (RecordInspector::classifyHeapSlot (vol, pg.data (), 1) == HeapSlotKind::BestspaceMap);

  // 5. Normal HEAP_CHAIN (flags == 0) whose slot 1 starts with "BMAP" must NOT be misclassified as bestspace.
  makeHeapPage (pg, vol, 69, 0x00, static_cast<int> (sizeof (HEAP_CHAIN)), 0, 2);
  putSlot (pg, vol, 1, 100, 64, REC_HOME, 0x50414D42u);
  CHECK (!RecordInspector::isHeapBestspaceMapPage (vol, pg.data ()));
  CHECK (RecordInspector::classifyHeapSlot (vol, pg.data (), 1) == HeapSlotKind::UserRecord);
  std::printf ("  ok  synthetic PAGE_HEAP HEAP_CHAIN (40B/+32), pre/post-CBRD-27761 bestspace, and no-BMAP-false-positive verified\n");

  // 5b. P1-3 synthetic describeSlot / describeSlotShort checks on sf=1 and sf=0.
  {
    const std::string v0Sf0 = std::string (argv[1]) + "/v0_sf0";
    writeSynthVol (v0Sf0, 0);
    Options o0;
    o0.dbArg = v0Sf0;
    o0.noTracker = true;
    VolumeRepository vols0;
    CHECK (vols0.resolveAndOpen (o0));
    FileRegistry files0;
    RecordInspector ri0 (vols0, files0);
    Volume &vol1 = vols.at (0);
    Volume &vol0 = vols0.at (0);

    std::vector<char> pgChain, pgHdr, pgBsmap, pgUserOos;
    makeHeapPage (pgChain, vol1, 65, 0x0A, static_cast<int> (sizeof (HEAP_CHAIN)), 0, 1);
    makeHeapPage (pgHdr, vol1, 66, 0x0A, 176, 0, 1);
    makeHeapPage (pgBsmap, vol1, 67, 0x0A, static_cast<int> (sizeof (HEAP_CHAIN)), HEAP_PAGE_FLAG_BESTSPACE, 2);
    putSlot (pgBsmap, vol1, 1, 100, 64, REC_HOME, 0x50414D42u);
    makeHeapPage (pgUserOos, vol1, 68, 0x00, static_cast<int> (sizeof (HEAP_CHAIN)), 0, 2);
    const uint32_t oosWordBe = 0x08000000u; // big-endian byte0 = 0x08 (OR_RECORD_FLAG_HAS_OOS)
    putSlot (pgUserOos, vol1, 1, 300, 16, REC_HOME, __builtin_bswap32 (oosWordBe));

    for (const auto &p : {std::make_pair (v0, &vol1), std::make_pair (v0Sf0, &vol0)})
      {
	writePage (p.first, 65, pgChain);
	writePage (p.first, 66, pgHdr);
	writePage (p.first, 67, pgBsmap);
	writePage (p.first, 68, pgUserOos);
      }

    // sf=1 assertions
    {
      const std::string dChain = ri.describeSlot (vol1, 65, 0);
      const std::string sChain = ri.describeSlotShort (vol1, 65, 0);
      CHECK (dChain.find ("heap chain (HEAP_CHAIN)") != std::string::npos && dChain.find ("[OOS]") == std::string::npos);
      CHECK (sChain.find ("heap chain (HEAP_CHAIN)") != std::string::npos && sChain.find ("[OOS]") == std::string::npos);

      const std::string dHdr = ri.describeSlot (vol1, 66, 0);
      const std::string sHdr = ri.describeSlotShort (vol1, 66, 0);
      CHECK (dHdr.find ("heap header (HEAP_HDR_STATS)") != std::string::npos && dHdr.find ("[OOS]") == std::string::npos);
      CHECK (sHdr.find ("heap header (HEAP_HDR_STATS)") != std::string::npos && sHdr.find ("[OOS]") == std::string::npos);

      const std::string dBs = ri.describeSlot (vol1, 67, 1);
      const std::string sBs = ri.describeSlotShort (vol1, 67, 1);
      CHECK (dBs.find ("bestspace map (HEAP_BSMAP)") != std::string::npos && dBs.find ("[OOS]") == std::string::npos);
      CHECK (sBs.find ("bestspace map (HEAP_BSMAP)") != std::string::npos && sBs.find ("[OOS]") == std::string::npos);

      const std::string dOos1 = ri.describeSlot (vol1, 68, 1);
      const std::string sOos1 = ri.describeSlotShort (vol1, 68, 1);
      CHECK (dOos1.find ("[OOS]") != std::string::npos);
      CHECK (sOos1.find ("[OOS]") != std::string::npos);
    }

    // sf=0 assertions (slot 0 meta labels still apply, user slot 1 never tagged [OOS])
    {
      const std::string dChain0 = ri0.describeSlot (vol0, 65, 0);
      CHECK (dChain0.find ("heap chain (HEAP_CHAIN)") != std::string::npos && dChain0.find ("[OOS]") == std::string::npos);
      const std::string dOos0 = ri0.describeSlot (vol0, 68, 1);
      const std::string sOos0 = ri0.describeSlotShort (vol0, 68, 1);
      CHECK (dOos0.find ("[OOS]") == std::string::npos);
      CHECK (sOos0.find ("[OOS]") == std::string::npos);
    }
    std::printf ("  ok  synthetic P1-3 slot labels and sf=0/sf=1 [OOS] gating verified\n");
  }

  // 5c. Synthetic findOverflowOwnerFile(): must reject HEAP_CHAIN prev_vpid collision and match HEAP_HDR_STATS via rootPage.
  {
    std::vector<char> pgChainCollision, pgHdrOwner;
    makeHeapPage (pgChainCollision, vol, 71, 0x0A, static_cast<int> (sizeof (HEAP_CHAIN)), 0, 1);
    makeHeapPage (pgHdrOwner, vol, 72, 0x0A, 176, 0, 1);
    const int prv = userAreaOffset ();
    auto *slBad = reinterpret_cast<SPAGE_SLOT *> (pgChainCollision.data () + prv + vol.userSize () - sizeof (SPAGE_SLOT));
    VPID fakePrev{};
    fakePrev.pageid = 70;
    fakePrev.volid = 0;
    std::memcpy (pgChainCollision.data () + prv + slBad->offset_to_record + offsetof (HEAP_CHAIN, prev_vpid),
		 &fakePrev, sizeof (fakePrev));

    auto *slGood = reinterpret_cast<SPAGE_SLOT *> (pgHdrOwner.data () + prv + vol.userSize () - sizeof (SPAGE_SLOT));
    VFID wantOvf{};
    wantOvf.fileid = 70;
    wantOvf.volid = 0;
    std::memcpy (pgHdrOwner.data () + prv + slGood->offset_to_record + offsetof (HEAP_HDR_STATS_PREFIX, ovf_vfid),
		 &wantOvf, sizeof (wantOvf));

    writePage (v0, 71, pgChainCollision);
    writePage (v0, 72, pgHdrOwner);

    FileRegistry ovfFiles;
    CHECK (ovfFiles.prepareShadow ());
    FILE_HEADER fh{};
    fh.self = {70, 0};
    fh.type = FILE_MULTIPAGE_OBJECT_HEAP;
    const int ovfIdx = ovfFiles.writeAdd (fh);
    fh.self = {60, 0};
    fh.type = FILE_HEAP;
    fh.vpid_sticky_first = {71, 0};
    (void) ovfFiles.writeAdd (fh);
    ovfFiles.commitShadow ();

    RecordInspector ovfRi (vols, ovfFiles);
    CHECK (ovfRi.findOverflowOwnerFile (ovfIdx, 1) == -1);

    CHECK (ovfFiles.prepareShadow ());
    fh.self = {61, 0};
    fh.type = FILE_HEAP;
    fh.vpid_sticky_first = {72, 0};
    const int goodIdx = ovfFiles.writeAdd (fh);
    ovfFiles.commitShadow ();
    CHECK (ovfRi.findOverflowOwnerFile (ovfIdx, 2) == goodIdx);
    std::printf ("  ok  synthetic findOverflowOwnerFile rejects HEAP_CHAIN collision and matches HEAP_HDR_STATS rootPage\n");
  }

  // 5. Real DBs comparison (before vs after dead counts + P1-3 slot 0 label assertions).
  for (int ai = 2; ai < argc; ai++)
    {
      Options dopts;
      dopts.dbArg = argv[ai];
      VolumeRepository dvols;
      CHECK (dvols.resolveAndOpen (dopts));
      FileRegistry dfiles;
      FileDiscovery ddisc (dvols, dfiles, false, false);
      CHECK (ddisc.discoverAll ());
      RecordInspector dri (dvols, dfiles);
      const int prv = userAreaOffset ();
      long heapPages = 0, oldDead = 0, newDead = 0, badSlot0 = 0, badBsmapSlot1 = 0;
      long expChain = 0, expHdrStats = 0, expBsmap = 0;
      long gotChain = 0, gotHdrStats = 0, gotBsmap = 0;
      for (int vi = 0; vi < dvols.count (); vi++)
	{
	  Volume &dv = dvols.at (vi);
	  std::vector<char> buf (static_cast<size_t> (dv.ioPageSize ()));
	  const auto &r = dv.read ();
	  for (DKNSECTS s = 0; s < dv.nSectTotal (); s++)
	    {
	      if (!r.stab[static_cast<size_t> (s)])
		{
		  continue;
		}
	      for (int p = 0; p < kSectNPages; p++)
		{
		  if (((r.pagebm[static_cast<size_t> (s)] >> p) & 1) == 0)
		    {
		      continue;
		    }
		  const PAGEID pid = static_cast<PAGEID> (s * kSectNPages + p);
		  if (!dv.readIoPage (pid, buf.data ()))
		    {
		      continue;
		    }
		  const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (buf.data ());
		  if (pr->ptype != PAGE_HEAP || (pr->pflag & 0x3) != 0)
		    {
		      continue;
		    }
		  heapPages++;
		  const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (buf.data () + prv);
		  bool curExpBsmap = false;
		  if (sp->num_slots >= 1 && sp->num_slots <= dv.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
		    {
		      const auto *sl0 = reinterpret_cast<const SPAGE_SLOT *> (buf.data () + prv + dv.userSize () - sizeof (SPAGE_SLOT));
		      if (sl0->offset_to_record > 0)
			{
			  if (sl0->record_length == sizeof (HEAP_CHAIN))
			    {
			      expChain++;
			      if (static_cast<int> (sl0->offset_to_record) + static_cast<int> (sizeof (HEAP_CHAIN)) <= dv.userSize ())
				{
				  HEAP_CHAIN hc{};
				  std::memcpy (&hc, buf.data () + prv + sl0->offset_to_record, sizeof (hc));
				  if ((hc.flags & HEAP_PAGE_FLAG_BESTSPACE) != 0)
				    {
				      expBsmap++;
				      curExpBsmap = true;
				    }
				}
			    }
			  else if (sl0->record_length > sizeof (HEAP_CHAIN))
			    {
			      expHdrStats++;
			    }
			}
		    }
		  const bool isBs = RecordInspector::isHeapBestspaceMapPage (dv, buf.data ());
		  if (isBs)
		    {
		      gotBsmap++;
		    }
		  if (curExpBsmap && sp->num_slots >= 2)
		    {
		      const auto *sl1 = reinterpret_cast<const SPAGE_SLOT *> (buf.data () + prv + dv.userSize () - 2 * sizeof (SPAGE_SLOT));
		      if (sl1->offset_to_record > 0)
			{
			  if (RecordInspector::classifyHeapSlot (dv, buf.data (), 1) != HeapSlotKind::BestspaceMap)
			    {
			      badBsmapSlot1++;
			    }
			  else
			    {
			      const std::string ds1 = dri.describeSlot (dv, pid, 1);
			      const std::string ss1 = dri.describeSlotShort (dv, pid, 1);
			      if (ds1.find ("bestspace map (HEAP_BSMAP)") == std::string::npos
				  || ss1.find ("bestspace map (HEAP_BSMAP)") == std::string::npos
				  || ds1.find ("[OOS]") != std::string::npos
				  || ss1.find ("[OOS]") != std::string::npos)
				{
				  badBsmapSlot1++;
				}
			    }
			}
		    }
		  oldDead += oldCountDead (dv, buf.data ());
		  long dl = 0, dd = 0;
		  dri.countPageDeadStats (dv, buf.data (), dl, dd);
		  newDead += dd;

		  const HeapSlotKind k0 = RecordInspector::classifyHeapSlot (dv, buf.data (), 0);
		  if (k0 == HeapSlotKind::HeapChain)
		    {
		      gotChain++;
		      const std::string ds0 = dri.describeSlot (dv, pid, 0);
		      const std::string ss0 = dri.describeSlotShort (dv, pid, 0);
		      if (ds0.find ("[OOS]") != std::string::npos || ss0.find ("[OOS]") != std::string::npos
			  || ds0.find ("heap chain (HEAP_CHAIN)") == std::string::npos
			  || ss0.find ("heap chain (HEAP_CHAIN)") == std::string::npos
			  || ds0.find ("heap header") != std::string::npos
			  || ss0.find ("heap header") != std::string::npos)
			{
			  badSlot0++;
			}
		    }
		  else if (k0 == HeapSlotKind::HeapHdrStats)
		    {
		      gotHdrStats++;
		      const std::string ds0 = dri.describeSlot (dv, pid, 0);
		      const std::string ss0 = dri.describeSlotShort (dv, pid, 0);
		      if (ds0.find ("[OOS]") != std::string::npos || ss0.find ("[OOS]") != std::string::npos
			  || ds0.find ("heap header (HEAP_HDR_STATS)") == std::string::npos
			  || ss0.find ("heap header (HEAP_HDR_STATS)") == std::string::npos
			  || ds0.find ("heap chain") != std::string::npos
			  || ss0.find ("heap chain") != std::string::npos)
			{
			  badSlot0++;
			}
		    }
		}
	    }
	}
      CHECK (gotChain == expChain && gotChain > 0);
      CHECK (gotHdrStats == expHdrStats && gotHdrStats > 0);
      CHECK (gotBsmap == expBsmap);
      if (expBsmap > 0)
	{
	  CHECK (gotBsmap > 0);
	}
      CHECK (badSlot0 == 0);
      CHECK (badBsmapSlot1 == 0);
      long liveHeapFiles = 0;
      for (int fi = 0; fi < dfiles.count (); fi++)
	{
	  const FileEntry &fe = dfiles[fi];
	  if (!fe.isTombstone () && (fe.ftype == FILE_HEAP || fe.ftype == FILE_HEAP_REUSE_SLOTS))
	    {
	      liveHeapFiles++;
	    }
	}
      CHECK (gotHdrStats == liveHeapFiles);
      int ovfCount = 0, ovfMatched = 0;
      for (int fi = 0; fi < dfiles.count (); fi++)
	{
	  const FileEntry &fe = dfiles[fi];
	  if (fe.isTombstone () || fe.ftype != FILE_MULTIPAGE_OBJECT_HEAP)
	    {
	      continue;
	    }
	  ovfCount++;
	  const int ow = dri.findOverflowOwnerFile (fi, 1);
	  CHECK (ow >= 0 && ow < dfiles.count ());
	  CHECK (dfiles[ow].ftype == FILE_HEAP || dfiles[ow].ftype == FILE_HEAP_REUSE_SLOTS);
	  ovfMatched++;
	}
      std::printf ("  ok  real DB %s: heapPages=%ld chain=%ld/%ld hdrStats=%ld/%ld heapFiles=%ld bsmap=%ld/%ld ovf=%d/%d oldDead=%ld newDead=%ld (fixed=%ld) badSlot0=%ld badBsmapSlot1=%ld\n",
		   argv[ai], heapPages, gotChain, expChain, gotHdrStats, expHdrStats, liveHeapFiles, gotBsmap, expBsmap,
		   ovfMatched, ovfCount, oldDead, newDead, oldDead - newDead, badSlot0, badBsmapSlot1);
    }
  return 0;
}
EOF

eval "$(sh "$ROOT/tools/build_standalone.sh" --print-env)"
(
  eval "set -- $VOLMAP_CXXFLAGS_Q $VOLMAP_INC_Q"
  "$VOLMAP_CXX" "$@" \
    "$TMP/test_heap_slots.cpp" \
    "$ROOT"/src/core/*.cpp "$ROOT"/src/storage/*.cpp "$ROOT"/src/monitor/DiskIoMonitor.cpp \
    -lpthread -o "$TMP/test_heap_slots"
)

"$TMP/test_heap_slots" "$TMP" "$@"
echo "-> PASS"
