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

/*
 * sanitizer_harness.cpp - dedicated ASan/UBSan/LSan/TSan/Valgrind stress harness.
 * Built only by tools/check-sanitizers.sh (not part of the production cub_volmap binary).
 */

#include "analysis/DiagnosticsEngine.hpp"
#include "analysis/FragmentationAnalyzer.hpp"
#include "core/DatabaseConfig.hpp"
#include "core/FormatUtil.hpp"
#include "core/Options.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "render/CellModel.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FdCache.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/Volume.hpp"
#include "storage/VolumeRepository.hpp"
#include "tui/FileListOverlay.hpp"
#include "tui/PreviewPanel.hpp"
#include "tui/TerminalGuard.hpp"
#include "tui/WorkerPool.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "HARNESS CHECK FAILED at line %d: %s\n", __LINE__, #cond);                \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  void rmTree (const std::string &dir)
  {
    const std::string cmd = "rm -rf \"" + dir + "\"";
    (void) std::system (cmd.c_str ());
  }

  std::string makeTmpDir (const char *tag)
  {
    std::string tmpl = std::string ("/tmp/volmap-san-") + tag + ".XXXXXX";
    std::vector<char> buf (tmpl.begin (), tmpl.end ());
    buf.push_back ('\0');
    char *res = ::mkdtemp (buf.data ());
    CHECK (res != nullptr);
    return std::string (res);
  }

  void writeSynthVolume (const std::string &path, int volid, DB_VOLPURPOSE purpose, DKNSECTS nsectTotal,
			 PAGEID stabFirst, unsigned char stabByte, int physicalSects, DKNPAGES stabNPages = 1)
  {
    const int pgsz = 16384;
    const int prv = userAreaOffset ();
    const off_t totalBytes = static_cast<off_t> (physicalSects) * kSectNPages * pgsz;
    std::vector<char> page (pgsz, 0);

    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK (fd >= 0);
    CHECK (::ftruncate (fd, totalBytes) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = pgsz;
    vhdr->volid = static_cast<INT16> (volid);
    vhdr->purpose = purpose;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = nsectTotal;
    vhdr->stab_npages = stabNPages;
    vhdr->stab_first_page = stabFirst;
    vhdr->sys_lastpage = 4;
    vhdr->boot_hfid = {{-1, -1}, -1};
    CHECK (::pwrite (fd, page.data (), pgsz, 0) == pgsz);

    std::memset (page.data (), 0, pgsz);
    for (int b = 0; b < (nsectTotal + 7) / 8 && b < pgsz - prv; b++)
      {
	page[static_cast<size_t> (prv + b)] = static_cast<char> (stabByte);
      }
    if (stabFirst >= 1 && static_cast<off_t> (stabFirst + 1) * pgsz <= totalBytes)
      {
	CHECK (::pwrite (fd, page.data (), pgsz, static_cast<off_t> (stabFirst) * pgsz) == pgsz);
      }
    ::close (fd);
  }

  void testCorruptSlotsAndLongClassName ()
  {
    const std::string dir = makeTmpDir ("slots");
    const std::string volPath = dir + "/db0";
    writeSynthVolume (volPath, 0, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x03, 2);

    const int pgsz = 16384;
    const int prv = userAreaOffset ();
    const int userSz = pgsz - prv - 8;

    /* Page 6: corrupt SPAGE_HEADER (num_slots = 30000) to verify zero OOB access. */
    {
      std::vector<char> pg (pgsz, 0);
      auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (pg.data ());
      pr->pageid = 6;
      pr->volid = 0;
      pr->ptype = PAGE_HEAP;
      auto *sp = reinterpret_cast<SPAGE_HEADER *> (pg.data () + prv);
      sp->num_slots = 30000;
      sp->num_records = 25000;
      sp->total_free = 100;
      const int fd = ::open (volPath.c_str (), O_RDWR);
      CHECK (fd >= 0);
      CHECK (::pwrite (fd, pg.data (), pgsz, 6LL * pgsz) == pgsz);
      ::close (fd);
    }

    /* Page 5: valid slotted page with 90-byte UTF-8 class name. */
    const std::string longName = "dba.very_long_table_name_for_reporting_purposes_2026_utf8_한글테이블이름_archive_v2";
    {
      std::vector<char> pg (pgsz, 0);
      auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (pg.data ());
      pr->pageid = 5;
      pr->volid = 0;
      pr->ptype = PAGE_HEAP;
      auto *sp = reinterpret_cast<SPAGE_HEADER *> (pg.data () + prv);
      sp->num_slots = 1;
      sp->num_records = 1;
      const int recOff = static_cast<int> (sizeof (SPAGE_HEADER));
      const int recLen = 9 + 1 + static_cast<int> (longName.size ()) + 1;
      const uint32_t repBig = __builtin_bswap32 (OR_OFFSET_SIZE_1BYTE);
      std::memcpy (pg.data () + prv + recOff, &repBig, sizeof (repBig));
      pg[static_cast<size_t> (prv + recOff + 8)] = 1;
      pg[static_cast<size_t> (prv + recOff + 9)] = static_cast<char> (static_cast<unsigned char> (longName.size ()));
      std::memcpy (pg.data () + prv + recOff + 10, longName.data (), longName.size ());
      pg[static_cast<size_t> (prv + recOff + 10 + static_cast<int> (longName.size ()))] = '\0';
      auto *slot = reinterpret_cast<SPAGE_SLOT *> (pg.data () + prv + userSz - sizeof (SPAGE_SLOT));
      slot->offset_to_record = static_cast<unsigned int> (recOff);
      slot->record_length = static_cast<unsigned int> (recLen);
      slot->record_type = REC_HOME;
      const int fd = ::open (volPath.c_str (), O_RDWR);
      CHECK (fd >= 0);
      CHECK (::pwrite (fd, pg.data (), pgsz, 5LL * pgsz) == pgsz);
      ::close (fd);
    }

    const std::string vinf = dir + "/db_vinf";
    {
      FILE *vf = std::fopen (vinf.c_str (), "w");
      CHECK (vf != nullptr);
      std::fprintf (vf, "0 %s\n", volPath.c_str ());
      std::fclose (vf);
    }

    Options opts;
    opts.dbArg = vinf;
    opts.finalize ();
    VolumeRepository repo;
    CHECK (repo.resolveAndOpen (opts));

    FileRegistry files;
    FILE_HEADER fh1{};
    fh1.self = {10, 0};
    fh1.type = FILE_HEAP;
    const int i1 = files.add (fh1);
    files[i1].classOid = {6, 20000, 0}; // corrupt slotid=20000 in num_slots=30000 page

    FILE_HEADER fh2{};
    fh2.self = {11, 0};
    fh2.type = FILE_HEAP;
    const int i2 = files.add (fh2);
    files[i2].classOid = {5, 0, 0};

    RecordInspector insp (repo, files);
    CHECK (insp.resolveClassName (files[i1]) == "?");
    CHECK (insp.resolveClassName (files[i2]) == longName);
    const std::string slotDesc = insp.describeSlot (repo.at (0), 6, 20000);
    CHECK (!slotDesc.empty ());

    std::vector<char> pgBuf (pgsz, 0);
    CHECK (repo.at (0).readIoPage (6, pgBuf.data ()));
    long del = 0, dead = 0;
    insp.countPageDeadStats (repo.at (0), pgBuf.data (), del, dead);

    rmTree (dir);
    std::printf ("  ok   corrupt SPAGE_HEADER bounds + 90-byte className (%zuB)\n", longName.size ());
  }

  void testCyclicExtdataAndBadVolumes ()
  {
    const std::string dir = makeTmpDir ("cycle");
    const std::string volPath = dir + "/db0";
    writeSynthVolume (volPath, 0, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x03, 2);

    /* File header on pg 64 (sector 1) whose partial FTAB vpid_next loops back to pg 64. */
    const int pgsz = 16384;
    const int prv = userAreaOffset ();
    {
      std::vector<char> pg (pgsz, 0);
      auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (pg.data ());
      pr->pageid = 64;
      pr->volid = 0;
      pr->ptype = PAGE_FTAB;
      auto *fh = reinterpret_cast<FILE_HEADER *> (pg.data () + prv);
      fh->self = {64, 0};
      fh->type = FILE_HEAP;
      fh->n_page_total = 64;
      fh->n_sector_total = 1;
      fh->vpid_sticky_first = {-1, -1};
      fh->offset_to_partial_ftab = static_cast<INT16> (sizeof (FILE_HEADER));
      fh->offset_to_full_ftab = -1;
      auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (pg.data () + prv + fh->offset_to_partial_ftab);
      ext->vpid_next = {64, 0}; // cycle!
      ext->max_size = 1024;
      ext->n_items = 1;
      ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
      const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
      auto *ps = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
      ps->vsid = {1, 0};
      ps->page_bitmap = 0x1;
      const int fd = ::open (volPath.c_str (), O_RDWR);
      CHECK (fd >= 0);
      CHECK (::pwrite (fd, pg.data (), pgsz, 64LL * pgsz) == pgsz);
      ::close (fd);
    }

    /* Second volume with stab_npages=0 -> SkipCause::Damaged/Unrecognized, plus long skipped path. */
    std::string deepSub = dir;
    for (int i = 0; i < 45; i++)
      {
	deepSub += "/seg_0123456789abcdef";
	CHECK (::mkdir (deepSub.c_str (), 0755) == 0);
      }
    const std::string badVol = deepSub + "/badvol";
    writeSynthVolume (badVol, 2, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x03, 2, /*stabNPages=*/0);

    const std::string vinf = dir + "/db_vinf";
    {
      FILE *vf = std::fopen (vinf.c_str (), "w");
      CHECK (vf != nullptr);
      std::fprintf (vf, "0 %s\n2 %s\n", volPath.c_str (), badVol.c_str ());
      std::fclose (vf);
    }

    Options opts;
    opts.dbArg = vinf;
    opts.finalize ();
    VolumeRepository repo;
    CHECK (repo.resolveAndOpen (opts));
    CHECK (repo.count () == 1);
    CHECK (repo.skipped ().size () == 1);

    FileRegistry files;
    FileDiscovery disc (repo, files, /*noTracker=*/true, /*fullSweep=*/false);
    CHECK (disc.discoverAll ());
    CHECK (disc.refresh ());

    BufferPoolSnapshot bm;
    RecordInspector insp (repo, files);
    const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, repo, files, bm, insp);
    CHECK (!rep.findings.empty ());

    rmTree (dir);
    std::printf ("  ok   cyclic extdata loop termination + stab_npages==0 + long skipped JSON\n");
  }

  void testBufferPoolSnapshotAndLiveDb (const std::string &dbArg)
  {
    const std::string dir = makeTmpDir ("bcb");
    const std::string bcbPath = dir + "/test.bcb";

    /* 1. Bad magic & truncated file. */
    {
      FILE *fp = std::fopen (bcbPath.c_str (), "wb");
      CHECK (fp != nullptr);
      std::fprintf (fp, "NOTACBCBMAP");
      std::fclose (fp);
      VolumeRepository emptyRepo;
      BufferPoolSnapshot bm;
      bm.configure (bcbPath, "testdb");
      CHECK (!bm.load (emptyRepo));
    }

    /* 2. Valid header + sub-second reload trigger. */
    struct BcbHdr
    {
      char magic[8];
      uint32_t version, reclen;
      int64_t tsSec, tsNsec;
      int32_t nbuf, nrec, dirty, pagesize;
      uint64_t logAppend, logNxio, logEof, oldestDirty;
      char db[32];
    };
    {
      FILE *fp = std::fopen (bcbPath.c_str (), "wb");
      CHECK (fp != nullptr);
      BcbHdr h{};
      std::memcpy (h.magic, "CBCBMAP1", 8);
      h.version = 1;
      h.reclen = static_cast<uint32_t> (sizeof (BufmapRecord));
      h.nrec = 0;
      std::snprintf (h.db, sizeof (h.db), "testdb");
      CHECK (std::fwrite (&h, sizeof (h), 1, fp) == 1);
      std::fclose (fp);
    }
    {
      VolumeRepository emptyRepo;
      BufferPoolSnapshot bm;
      bm.configure (bcbPath, "testdb");
      CHECK (bm.load (emptyRepo));
      CHECK (!bm.reloadIfChanged (emptyRepo));
      struct stat st{};
      CHECK (::stat (bcbPath.c_str (), &st) == 0);
      struct timespec ts[2] = {st.st_atim, st.st_mtim};
      ts[1].tv_nsec = (st.st_mtim.tv_nsec + 1000000L) % 1000000000L;
      const int fd = ::open (bcbPath.c_str (), O_RDWR);
      CHECK (fd >= 0);
      CHECK (::futimens (fd, ts) == 0);
      ::close (fd);
      CHECK (bm.reloadIfChanged (emptyRepo));
    }
    {
      const std::string volPath = dir + "/vol0";
      writeSynthVolume (volPath, 0, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x03, 2);
      const std::string vinf = dir + "/testdb_vinf";
      {
	FILE *vf = std::fopen (vinf.c_str (), "w");
	CHECK (vf != nullptr);
	std::fprintf (vf, "0 %s\n", volPath.c_str ());
	std::fclose (vf);
      }
      Options vopts;
      vopts.dbArg = vinf;
      vopts.finalize ();
      VolumeRepository repo;
      CHECK (repo.resolveAndOpen (vopts));

      /* Write 1 clean record referencing vol 0 page 5. */
      FILE *fp = std::fopen (bcbPath.c_str (), "wb");
      CHECK (fp != nullptr);
      BcbHdr h{};
      std::memcpy (h.magic, "CBCBMAP1", 8);
      h.version = 1;
      h.reclen = static_cast<int> (sizeof (BufmapRecord));
      h.nrec = 1;
      h.nbuf = 1;
      std::snprintf (h.db, sizeof (h.db), "testdb");
      CHECK (std::fwrite (&h, sizeof (h), 1, fp) == 1);
      BufmapRecord rec{};
      rec.volid = 0;
      rec.pageid = 5;
      CHECK (std::fwrite (&rec, sizeof (rec), 1, fp) == 1);
      std::fclose (fp);

      BufferPoolSnapshot bm;
      bm.configure (bcbPath, "testdb");
      CHECK (bm.load (repo));
      CHECK (repo.at (0).bufmap ().available ());
      CHECK (repo.at (0).bufmap ().total == 1);
      CHECK (!bm.reloadIfChanged (repo));

      /* Simulate volume auto-extend commit clearing vol.bufmap() while .bcb stat is unchanged. */
      repo.at (0).bufmap () = VolumeBufmapData{};
      CHECK (!repo.at (0).bufmap ().available ());
      CHECK (bm.reloadIfChanged (repo));
      CHECK (repo.at (0).bufmap ().available ());
      CHECK (repo.at (0).bufmap ().total == 1);
      CHECK (repo.at (0).bufmap ().freed == 1);

      /* Once progressive scan populates pagebm, syncWithVolumes() corrects freed counter. */
      repo.at (0).write ().pagebm[0] |= (1ULL << 5);
      CHECK (bm.syncWithVolumes (repo));
      CHECK (repo.at (0).bufmap ().freed == 0);

      /* Truncated rewrite clears loaded_ and does not poison mtime cache so valid rewrite retries. */
      {
	FILE *tf = std::fopen (bcbPath.c_str (), "wb");
	CHECK (tf != nullptr);
	std::fwrite ("BAD", 1, 3, tf);
	std::fclose (tf);
	CHECK (!bm.load (repo));
	CHECK (!bm.isLoaded ());
	FILE *vf2 = std::fopen (bcbPath.c_str (), "wb");
	CHECK (vf2 != nullptr);
	CHECK (std::fwrite (&h, sizeof (h), 1, vf2) == 1);
	CHECK (std::fwrite (&rec, sizeof (rec), 1, vf2) == 1);
	std::fclose (vf2);
	struct stat st{};
	CHECK (::stat (bcbPath.c_str (), &st) == 0);
	struct timespec ts[2] = {st.st_atim, st.st_mtim};
	ts[1].tv_nsec = (st.st_mtim.tv_nsec + 2000000L) % 1000000000L;
	const int fd = ::open (bcbPath.c_str (), O_RDWR);
	CHECK (fd >= 0);
	CHECK (::futimens (fd, ts) == 0);
	::close (fd);
	CHECK (bm.reloadIfChanged (repo));
	CHECK (bm.isLoaded ());
      }

      /* Mismatched db name is rejected from header before reading records, and stat prevents reload loop. */
      {
	BcbHdr mh{};
	std::memcpy (mh.magic, "CBCBMAP1", 8);
	mh.version = 1;
	mh.reclen = static_cast<int> (sizeof (BufmapRecord));
	mh.nrec = 1000000;
	std::snprintf (mh.db, sizeof (mh.db), "otherdb");
	FILE *mf = std::fopen (bcbPath.c_str (), "wb");
	CHECK (mf != nullptr);
	CHECK (std::fwrite (&mh, sizeof (mh), 1, mf) == 1);
	std::fclose (mf);
	struct stat st{};
	CHECK (::stat (bcbPath.c_str (), &st) == 0);
	struct timespec ts[2] = {st.st_atim, st.st_mtim};
	ts[1].tv_nsec = (st.st_mtim.tv_nsec + 3000000L) % 1000000000L;
	const int fd = ::open (bcbPath.c_str (), O_RDWR);
	CHECK (fd >= 0);
	CHECK (::futimens (fd, ts) == 0);
	::close (fd);
	CHECK (!bm.load (repo));
	CHECK (!bm.isLoaded ());
	CHECK (bm.summary ().find ("otherdb") != std::string::npos);
	CHECK (!bm.reloadIfChanged (repo));
      }

      /* 2c. refreshHeaderForWrite(&oom) distinguishes normal no-growth from OOM; abortScan() halts scan;
       *     FILE_TEMP fileIdentityLine omits '[not in the file tracker]'. */
      bool oom = true;
      CHECK (!repo.at (0).refreshHeaderForWrite (&oom));
      CHECK (!oom);
      FileRegistry f2;
      FILE_HEADER fhT{};
      fhT.self = {5, 0};
      fhT.type = FILE_TEMP;
      const int ti = f2.add (fhT);
      CHECK (ti >= 0);
      repo.at (0).write ().owner[0] = ti;
      RecordInspector insp2 (repo, f2);
      const std::string idLine = insp2.fileIdentityLine (repo.at (0), 0, 1, false);
      CHECK (idLine.find ("not in the file tracker") == std::string::npos);

      FileDiscovery d2 (repo, f2, true, false);
      d2.beginProgressive ();
      CHECK (d2.isScanActive ());
      d2.abortScan ();
      CHECK (!d2.isScanActive ());
    }

    /* 2b. TerminalGuard::enter() cleanly rejects redirected stdin without UB. */
    {
      const int savedIn = ::dup (0);
      const int devNull = ::open ("/dev/null", O_RDONLY);
      CHECK (savedIn >= 0 && devNull >= 0);
      CHECK (::dup2 (devNull, 0) == 0);
      ::close (devNull);
      TerminalGuard tg;
      CHECK (!tg.enter ());
      CHECK (::dup2 (savedIn, 0) == 0);
      ::close (savedIn);
    }

    rmTree (dir);

    /* 3. Optional live DB memory/UI rendering pass. */
    if (!dbArg.empty ())
      {
	Options opts;
	opts.dbArg = dbArg;
	opts.residency = true;
	opts.finalize ();
	VolumeRepository repo;
	if (repo.resolveAndOpen (opts))
	  {
	    FileRegistry files;
	    FileDiscovery disc (repo, files, false, false);
	    CHECK (disc.discoverAll ());
	    if (repo.count () > 0)
	      {
		(void) repo.at (0).readResidency ();
	      }
	    RecordInspector insp (repo, files);
	    BufferPoolSnapshot bm;
	    HighlightState hl{};
	    FileListOverlay flo;
	    for (int vi = 0; vi < repo.count (); vi++)
	      {
		Volume &v = repo.at (vi);
		flo.rebuild (v, files);
		int prevMaj = -1, tone = 0;
		const long tot = v.totalPages ();
		for (long p = 0; p < tot; p += kSectNPages)
		  {
		    const MapCell mc = CellRenderer::classify (v, files, opts.residency, bm, false, hl, p, kSectNPages,
							       tot, prevMaj, tone, false);
		    char sbuf[kCellStrMax];
		    CellRenderer::paint (mc, files, hl, false, kPaintLeadReset | kPaintBgReset, sbuf, sizeof (sbuf));
		  }
		(void) insp.fileIdentityLine (v, 0, disc.trackerState ());
	      }
	    (void) DiagnosticsEngine::evaluate (opts, repo, files, bm, insp);
	  }
      }
    std::printf ("  ok   BufferPoolSnapshot + live/synthetic CellRenderer & FileListOverlay pass\n");
  }

  void testReviewRegressionInvariants ()
  {
    const std::string dir = makeTmpDir ("rev6");

    /* 1. System-sector tail (p0 > sys_lastpage inside system sector) renders '_' instead of '?'. */
    const std::string v0 = dir + "/db_v0";
    const std::string v1Mismatch = dir + "/db_v1_mis";
    writeSynthVolume (v0, 0, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x01, 2);
    writeSynthVolume (v1Mismatch, 9, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x01, 2);

    /* 2. Synthetic _lgat with ASCII "1.6\0" embedded in db_creation before real "11.5.0" + metadata. */
    {
      std::vector<unsigned char> lgat (512, 0);
      std::memcpy (lgat.data () + 16, "CUBRID/LogActive", 16);
      std::memcpy (lgat.data () + 48, "1.6\0", 4);
      std::memcpy (lgat.data () + 64, "11.5.0", 7);
      const INT16 iop = 16384, logp = 16384;
      std::memcpy (lgat.data () + 64 + 20, &iop, sizeof (iop));
      std::memcpy (lgat.data () + 64 + 22, &logp, sizeof (logp));
      lgat[64 + 24] = 1;
      FILE *lf = std::fopen ((dir + "/db_lgat").c_str (), "wb");
      CHECK (lf != nullptr);
      CHECK (std::fwrite (lgat.data (), 1, lgat.size (), lf) == lgat.size ());
      std::fclose (lf);
    }

    /* 3. vinf with volid mismatch & duplicate volid entries. */
    const std::string vinf = dir + "/db_vinf";
    {
      FILE *vf = std::fopen (vinf.c_str (), "w");
      CHECK (vf != nullptr);
      std::fprintf (vf, "0 %s\n1 %s\n", v0.c_str (), v1Mismatch.c_str ());
      std::fclose (vf);
    }
    const std::string vinfDup = dir + "/dup_vinf";
    {
      FILE *vf = std::fopen (vinfDup.c_str (), "w");
      CHECK (vf != nullptr);
      std::fprintf (vf, "0 %s\n0 %s\n", v0.c_str (), v0.c_str ());
      std::fclose (vf);
    }

    const LogHeaderInfo lhi = DatabaseConfig::readActiveLogHeader (vinf);
    CHECK (lhi.found);
    CHECK (lhi.release == "11.5.0");
    CHECK (lhi.shutdownState == 1);

    Options opts;
    opts.dbArg = vinf;
    opts.finalize ();
    VolumeRepository repo;
    CHECK (repo.resolveAndOpen (opts));
    CHECK (repo.count () == 1);
    CHECK (repo.at (0).volId () == 0);
    CHECK (repo.skipped ().size () == 1);
    CHECK (repo.skipped ()[0].cause == SkipCause::Damaged);

    FileRegistry files;
    HighlightState hl;
    BufferPoolSnapshot bm;
    int prevMaj = -1, tone = 0;
    const MapCell headCell = CellRenderer::classify (repo.at (0), files, false, bm, false, hl, 0, 16,
						     repo.at (0).totalPages (), prevMaj, tone, false);
    const MapCell tailCell = CellRenderer::classify (repo.at (0), files, false, bm, false, hl, 16, 16,
						     repo.at (0).totalPages (), prevMaj, tone, false);
    CHECK (headCell.state == '#');
    CHECK (tailCell.state == '_');

    Options dupOpts;
    dupOpts.dbArg = vinfDup;
    dupOpts.finalize ();
    VolumeRepository dupRepo;
    CHECK (dupRepo.resolveAndOpen (dupOpts));
    CHECK (dupRepo.count () == 1);
    CHECK (dupRepo.skipped ().size () == 1);
    CHECK (dupRepo.skipped ()[0].cause == SkipCause::Damaged);

    rmTree (dir);

    /* 4. jsonEscape validates UTF-8 and escapes 0x7F / lone invalid bytes. */
    const std::string esc = FormatUtil::jsonEscape (std::string ("한글\x7f") + "\xc3");
    CHECK (esc == "한글\\u007f\\u00c3");

    /* 5. FragmentationAnalyzer tracks >8 distinct peers (dominant 10th neighbour wins). */
    {
      const std::string pdir = makeTmpDir ("frag");
      const std::string pv = pdir + "/frag_v0";
      writeSynthVolume (pv, 0, DB_PERMANENT_DATA_PURPOSE, 32, 1, 0xff, 32);
      FdCache fc;
      Volume fvol (pv, fc);
      OpenError fErr;
      CHECK (fvol.openAndParse (VolumeLayout::V114Plus, VersionMatch{}, -1, fErr));
      FileRegistry ffiles;
      for (int i = 0; i < 11; i++)
	{
	  FILE_HEADER fh{};
	  fh.self = {static_cast<PAGEID> ((i + 1) * 64), 0};
	  fh.type = FILE_HEAP;
	  CHECK (ffiles.add (fh) == i);
	}
      /* Alternate file 0 with files 1..8 once each, then with file 9 three times. */
      auto &ow = fvol.write ().owner;
      int s = 1;
      for (int p = 1; p <= 8; p++)
	{
	  ow[static_cast<size_t> (s++)] = 0;
	  ow[static_cast<size_t> (s++)] = p;
	}
      for (int rep = 0; rep < 3; rep++)
	{
	  ow[static_cast<size_t> (s++)] = 0;
	  ow[static_cast<size_t> (s++)] = 9;
	}
      const auto frag = FragmentationAnalyzer::analyzeVolume (fvol, ffiles);
      bool foundF0 = false;
      for (const auto &fe : frag)
	{
	  if (fe.fileIdx == 0)
	    {
	      foundF0 = true;
	      CHECK (fe.peerIdx == 9);
	      CHECK (fe.peerBoundaries >= 5);
	    }
	}
      CHECK (foundF0);
      rmTree (pdir);
    }

    /* 6. DiagnosticsEngine::evaluate separates skipped sweep (note) from unowned sectors (finding). */
    {
      const std::string sdir = makeTmpDir ("sweep");
      const std::string sv = sdir + "/sw_v0";
      const std::string svinf = sdir + "/sw_vinf";
      writeSynthVolume (sv, 0, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x03, 2);
      FILE *vf = std::fopen (svinf.c_str (), "w");
      CHECK (vf != nullptr);
      std::fprintf (vf, "0 %s\n", sv.c_str ());
      std::fclose (vf);
      Options sopts;
      sopts.dbArg = svinf;
      sopts.check = true;
      sopts.finalize ();
      VolumeRepository srepo;
      CHECK (srepo.resolveAndOpen (sopts));
      FileRegistry sfiles;
      BufferPoolSnapshot sbm;
      RecordInspector sinsp (srepo, sfiles);
      const DiagnosticReport skippedRep = DiagnosticsEngine::evaluate (sopts, srepo, sfiles, sbm, sinsp, 300);
      CHECK (!skippedRep.hasFindings ());
      CHECK (!skippedRep.shouldExit2 (sopts));
      CHECK (!skippedRep.notes.empty () && skippedRep.notes[0].kind == "sweep_skipped");
      const DiagnosticReport realRep = DiagnosticsEngine::evaluate (sopts, srepo, sfiles, sbm, sinsp, 0);
      CHECK (realRep.hasFindings ());
      CHECK (realRep.shouldExit2 (sopts));
      CHECK (realRep.findings[0].kind == "unknown_owner_sectors");

      /* 6b. Repeated locateTracker / tryFileHeader never duplicates boot-heap FileEntry. */
      {
	const int pgsz = 16384;
	const int prv = userAreaOffset ();
	std::vector<char> pg (pgsz, 0);
	const int vfd = ::open (sv.c_str (), O_RDWR);
	CHECK (vfd >= 0);
	CHECK (::pread (vfd, pg.data (), pgsz, 0) == pgsz);
	auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (pg.data () + prv);
	vhdr->boot_hfid = {{64, 0}, 64};
	CHECK (::pwrite (vfd, pg.data (), pgsz, 0) == pgsz);

	std::memset (pg.data (), 0, pgsz);
	auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (pg.data ());
	pr->pageid = 64;
	pr->volid = 0;
	pr->ptype = PAGE_FTAB;
	auto *fh = reinterpret_cast<FILE_HEADER *> (pg.data () + prv);
	fh->self = {64, 0};
	fh->type = FILE_HEAP;
	fh->n_page_total = 1;
	fh->n_sector_total = 1;
	fh->offset_to_partial_ftab = -1;
	fh->offset_to_full_ftab = -1;
	CHECK (::pwrite (vfd, pg.data (), pgsz, static_cast<off_t> (64) * pgsz) == pgsz);
	::close (vfd);

	VolumeRepository frepo;
	CHECK (frepo.resolveAndOpen (sopts));
	FileRegistry ffiles2;
	FileDiscovery fdisc (frepo, ffiles2, /*noTracker=*/false, /*fullSweep=*/false);
	CHECK (fdisc.discoverAll ());
	CHECK (ffiles2.count () == 1);
	ffiles2.writeAt (0).sects.clear ();
	CHECK (fdisc.refresh ());
	CHECK (ffiles2.count () == 1);
      }

      rmTree (sdir);
    }

    std::printf ("  ok   sys-sector tail '_', _lgat fixed-magic parse, vinf mismatch & dup, jsonEscape, frag peers, sweep note\n");
  }

  void runMemoryMode (const std::string &dbArg)
  {
    std::printf ("[harness --mode=memory]\n");
    testCorruptSlotsAndLongClassName ();
    testCyclicExtdataAndBadVolumes ();
    testReviewRegressionInvariants ();
    testBufferPoolSnapshotAndLiveDb (dbArg);
  }

  void testFdCachePinnedRace ()
  {
    const std::string dir = makeTmpDir ("fd");
    const std::string p = dir + "/vol0";
    writeSynthVolume (p, 0, DB_PERMANENT_DATA_PURPOSE, 2, 1, 0x03, 2);
    {
      FdCache fc;
      fc.setPinned (true);
      Volume vol (p, fc);
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      std::vector<int> fds (8, -2);
      std::vector<std::thread> ths;
      for (int i = 0; i < 8; i++)
	{
	  ths.emplace_back ([&, i] () {
	    ready.fetch_add (1, std::memory_order_release);
	    while (!go.load (std::memory_order_acquire))
	      {
	      }
	    fds[static_cast<size_t> (i)] = vol.fd ();
	  });
	}
      while (ready.load (std::memory_order_acquire) < 8)
	{
	}
      go.store (true, std::memory_order_release);
      for (auto &t : ths)
	{
	  t.join ();
	}
      CHECK (fds[0] >= 0);
      for (int i = 1; i < 8; i++)
	{
	  CHECK (fds[static_cast<size_t> (i)] == fds[0]);
	}
    }
    rmTree (dir);
    std::printf ("  ok   FdCache pinned 8-thread concurrent open\n");
  }

  void testWorkerPoolTsanStress (const std::string &dbArg)
  {
    std::string dirToClean;
    std::string effDb = dbArg;
    if (effDb.empty ())
      {
	dirToClean = makeTmpDir ("tsan");
	const std::string p = dirToClean + "/tdb0";
	writeSynthVolume (p, 0, DB_PERMANENT_DATA_PURPOSE, 32, 1, 0xff, 32);
	effDb = dirToClean + "/tdb_vinf";
	FILE *vf = std::fopen (effDb.c_str (), "w");
	CHECK (vf != nullptr);
	std::fprintf (vf, "0 %s\n", p.c_str ());
	std::fclose (vf);
      }

    Options opts;
    opts.dbArg = effDb;
    opts.residency = true;
    opts.finalize ();

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.count () > 0);

    DiskIoMonitor io;
    io.begin (vols.at (0).path (), 0);

    FileRegistry files;
    FileDiscovery disc (vols, files, /*noTracker=*/false, /*fullSweep=*/false);
    disc.beginProgressive ();

    std::atomic<bool> hold{false};
    std::atomic<unsigned> refreshGen{0};
    WorkerPool workers (vols, disc, io, hold, refreshGen);
    CHECK (workers.start ());

    RecordInspector insp (vols, files);
    BufferPoolSnapshot bm;
    HighlightState hl{};
    FileListOverlay flo;
    PreviewPanel sectPanel;
    PreviewPanel pagePanel;
    sectPanel.ensure (8, 32);
    pagePanel.ensure (8, 32);

    bool requestedRefreshes = false;
    int refreshLoops = 0;

    for (int frame = 0; frame < 60 && (disc.isScanActive () || refreshLoops < 3); frame++)
      {
	workers.beginUiRead ();
	if (vols.count () > 0)
	  {
	    Volume &vol = vols.at (0);
	    flo.rebuild (vol, files);
	    int prevMaj = -1, tone = 0;
	    const long step = std::max<long> (kSectNPages, (vol.totalPages () / 64 + kSectNPages - 1) & ~(kSectNPages - 1));
	    const long tot = vol.totalPages ();
	    for (long p = 0; p < tot; p += step)
	      {
		const MapCell mc = CellRenderer::classify (vol, files, opts.residency, bm, disc.isScanActive (), hl, p,
							   step, tot, prevMaj, tone, false);
		char sbuf[kCellStrMax];
		CellRenderer::paint (mc, files, hl, false, kPaintLeadReset | kPaintBgReset, sbuf, sizeof (sbuf));
	      }
	    for (int r = 0; r < flo.count () && r < 10; r++)
	      {
		FileEntry &fe = files[flo.row (r).fileIdx];
		if (!fe.isTombstone () && !OID_ISNULL (&fe.classOid))
		  {
		    (void) insp.resolveClassName (fe);
		  }
	      }
	    long sdel = 0, sdead = 0;
	    int pselCell = 0, pselTone = 0;
	    if (workers.warmSector (0, 0))
	      {
		(void) sectPanel.fillSectorSpan (vol, files, insp, opts.residency, false, disc.isScanActive (), 0, 0,
						 0, sdel, sdead, pselCell, pselTone);
		pagePanel.fillPageBytes (vol, files, insp, opts.residency, 0, -1, 0, pselTone);
	      }
	    (void) insp.describeCell (vol, step, 'F', flo.empty () ? -1 : flo.row (0).fileIdx, 0, kSectNPages, bm, false,
				      100, refreshGen.load (std::memory_order_relaxed), false);
	  }
	workers.endUiRead ();
	workers.noteUiFrameCompleted ();

	const WorkerNotice notice = workers.consumeNotice ();
	CHECK (notice != WorkerNotice::RefreshFailed);
	CHECK (notice != WorkerNotice::ScanFailed);

	if (!disc.isScanActive () && (!requestedRefreshes || notice == WorkerNotice::RefreshDone))
	  {
	    requestedRefreshes = true;
	    if (refreshLoops == 1)
	      {
		(void) workers.runWithListBarrier ([&] () {
		  const bool chg = vols.scanTempVolumes (opts.volFilter, true);
		  if (chg)
		    {
		      disc.syncVolumeList ();
		    }
		  return chg;
		});
	      }
	    workers.requestRefresh (0);
	    refreshLoops++;
	  }
	std::this_thread::sleep_for (std::chrono::milliseconds (15));
      }

    workers.stop ();
    /* Verify idle-blocking Worker A + Worker B stop() wakes both cleanly without lost wakeup. */
    CHECK (workers.start ());
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
    workers.stop ();
    if (!dirToClean.empty ())
      {
	rmTree (dirToClean);
      }
    std::printf ("  ok   WorkerPool 3-thread UI + Worker A (progressive/refresh/residency) + Worker B\n");
  }

  void runTsanMode (const std::string &dbArg)
  {
    std::printf ("[harness --mode=tsan]\n");
    testFdCachePinnedRace ();
    testWorkerPoolTsanStress (dbArg);
  }
} // namespace

int main (int argc, char **argv)
{
  std::string mode = "memory";
  std::string dbArg;
  for (int i = 1; i < argc; i++)
    {
      if (std::strncmp (argv[i], "--mode=", 7) == 0)
	{
	  mode = argv[i] + 7;
	}
      else
	{
	  dbArg = argv[i];
	}
    }

  if (mode == "memory")
    {
      runMemoryMode (dbArg);
    }
  else if (mode == "tsan")
    {
      runTsanMode (dbArg);
    }
  else
    {
      std::fprintf (stderr, "unknown mode: %s\n", mode.c_str ());
      return 1;
    }
  return 0;
}
