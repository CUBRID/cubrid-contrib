#include "core/Options.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"
#include "tui/WorkerPool.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO_P1_9 CHECK FAILED at line %d: %s\n", __LINE__, #cond);            \
	  std::exit (1);                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;
  constexpr DKNSECTS kNSect = 3;

  struct SectSpec
  {
    INT16 volid;
    DKNSECTS sectid;
    uint64_t bitmap;
  };

  void writeVol (const std::string &path, INT16 volid, int purpose, uint64_t stabMask)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK (fd >= 0);
    CHECK (::ftruncate (fd, static_cast<off_t> (kNSect) * kSectNPages * kPgSz) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = kPgSz;
    vhdr->volid = volid;
    vhdr->type = (purpose == DB_TEMPORARY_DATA_PURPOSE) ? DB_TEMPORARY_VOLTYPE : DB_PERMANENT_VOLTYPE;
    vhdr->purpose = static_cast<DB_VOLPURPOSE> (purpose);
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = kNSect;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{-1, -1}, -1};
    CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = volid;
    pr1->ptype = PAGE_VOLBITMAP;
    std::memcpy (page.data () + prv, &stabMask, sizeof (stabMask));
    CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeFileHeader (const std::string &path, INT16 volid, PAGEID pageid, FILE_TYPE ftype,
			int64_t timeCreation, const std::vector<SectSpec> &sects)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = 10;
    pr->lsa.offset = 32;

    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
    std::memset (fh, 0, sizeof (*fh));
    fh->type = ftype;
    fh->self = {pageid, volid};
    fh->time_creation = timeCreation;
    fh->n_sector_total = static_cast<int> (sects.size ());
    fh->n_page_total = 4 * static_cast<int> (sects.size ());
    fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
    fh->offset_to_full_ftab = -1;
    fh->offset_to_user_page_ftab = -1;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv + sizeof (FILE_HEADER));
    ext->max_size = static_cast<int> (sects.size ());
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->n_items = static_cast<int> (sects.size ());
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    auto *items = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
    for (size_t i = 0; i < sects.size (); i++)
      {
	items[i].vsid = {sects[i].sectid, sects[i].volid};
	items[i].page_bitmap = sects[i].bitmap;
      }

    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeVinf (const std::string &path, const std::vector<std::pair<int, std::string>> &entries)
  {
    FILE *fp = std::fopen (path.c_str (), "w");
    CHECK (fp != nullptr);
    for (const auto &e : entries)
      {
	std::fprintf (fp, "%d %s\n", e.first, e.second.c_str ());
      }
    std::fclose (fp);
  }

  bool waitScanDone (FileDiscovery &disc, int timeoutMs = 10000)
  {
    for (int i = 0; i < timeoutMs / 10; i++)
      {
	if (!disc.isScanActive ())
	  {
	    return true;
	  }
	std::this_thread::sleep_for (std::chrono::milliseconds (10));
      }
    return !disc.isScanActive ();
  }

  template <typename MutateFn>
  void runBarrierTest (VolumeRepository &vols, FileRegistry &files, FileDiscovery &disc, WorkerPool &workers,
		       const Options &opts, MutateFn &&mutateFn)
  {
    /* Hold UI read lock so progressive scan completes into commitPending instead of committing. */
    workers.beginUiRead ();
    disc.beginProgressive ();
    CHECK (workers.start ());
    /* Give Worker A enough time to finish the 3-sector scan and time out waitUiIdle(50) -> commitPending. */
    std::this_thread::sleep_for (std::chrono::milliseconds (250));

    /* Keep UI read lock held across runWithListBarrier so runPendingCommit CANNOT commit early:
     * Worker A times out waitUiIdle(50), hits listFrozen_==true, and runWithListBarrier mutates
     * the volume list deterministically while ctx.commitPending==true. */
    bool permChg = false;
    bool ran = false;
    bool changed = false;
    for (int attempt = 0; attempt < 50 && !ran; attempt++)
      {
	changed = workers.runWithListBarrier (
	    [&] () {
	      mutateFn ();
	      const bool c = vols.rescanLiveVolumes (opts.volFilter, true, permChg);
	      if (c)
		{
		  disc.syncVolumeList ();
		}
	      return c;
	    },
	    &ran);
	if (!ran)
	  {
	    std::this_thread::sleep_for (std::chrono::milliseconds (10));
	  }
      }
    workers.endUiRead ();
    CHECK (ran);
    CHECK (changed);
    workers.wakeWorkerA ();
    CHECK (waitScanDone (disc));
    workers.stop ();
    (void) files;
  }

  void caseAddVolume (const std::string &dir)
  {
    const std::string d = dir + "/add";
    CHECK (::mkdir (d.c_str (), 0755) == 0);
    const std::string v0 = d + "/tdb";
    const std::string v1 = d + "/tdb_x001";
    const std::string vinf = d + "/tdb_vinf";
    writeVol (v0, 0, DB_PERMANENT_DATA_PURPOSE, 0x03);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}});
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = true;
    opts.fullSweep = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    vols.pinAllFds ();
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    DiskIoMonitor io;
    std::atomic<bool> hold{false};
    std::atomic<unsigned> refreshGen{0};
    WorkerPool workers (vols, disc, io, hold, refreshGen);

    runBarrierTest (vols, files, disc, workers, opts, [&] () {
      writeVol (v1, 1, DB_PERMANENT_DATA_PURPOSE, 0x03);
      writeFileHeader (v1, 1, 64, FILE_HEAP, 101, {{1, 1, 0x0FULL}});
      writeVinf (vinf, {{0, v0}, {1, v1}});
    });

    CHECK (vols.count () == 2);
    CHECK (files.find (0, 64) >= 0);
    CHECK (files.find (1, 64) >= 0);
    std::printf ("PASS case (a): volume added during commitPending rescans cleanly\n");
  }

  void caseRemoveVolume (const std::string &dir)
  {
    const std::string d = dir + "/rem";
    CHECK (::mkdir (d.c_str (), 0755) == 0);
    const std::string v0 = d + "/tdb";
    const std::string t1 = d + "/tdb_t32766";
    const std::string vinf = d + "/tdb_vinf";
    writeVol (v0, 0, DB_PERMANENT_DATA_PURPOSE, 0x03);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 200, {{0, 1, 0x0FULL}});
    writeVol (t1, 32766, DB_TEMPORARY_DATA_PURPOSE, 0x03);
    writeFileHeader (t1, 32766, 64, FILE_TEMP, 201, {{32766, 1, 0x0FULL}});
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = true;
    opts.fullSweep = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.count () == 2);
    vols.pinAllFds ();
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    DiskIoMonitor io;
    std::atomic<bool> hold{false};
    std::atomic<unsigned> refreshGen{0};
    WorkerPool workers (vols, disc, io, hold, refreshGen);

    runBarrierTest (vols, files, disc, workers, opts, [&] () { CHECK (::unlink (t1.c_str ()) == 0); });

    CHECK (vols.count () == 1);
    CHECK (vols.findByVolId (0) != nullptr);
    CHECK (files.find (0, 64) >= 0);
    std::printf ("PASS case (b): volume removed during commitPending rescans cleanly\n");
  }

  void caseReorderVolume (const std::string &dir)
  {
    const std::string d = dir + "/ord";
    CHECK (::mkdir (d.c_str (), 0755) == 0);
    const std::string v0 = d + "/tdb";
    const std::string t1 = d + "/tdb_t32766";
    const std::string t2 = d + "/tdb_t32765";
    const std::string vinf = d + "/tdb_vinf";
    writeVol (v0, 0, DB_PERMANENT_DATA_PURPOSE, 0x03);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 300, {{0, 1, 0x0FULL}});
    writeVol (t1, 32766, DB_TEMPORARY_DATA_PURPOSE, 0x03);
    writeFileHeader (t1, 32766, 64, FILE_TEMP, 301, {{32766, 1, 0x0FULL}});
    writeVol (t2, 32765, DB_TEMPORARY_DATA_PURPOSE, 0x03);
    writeFileHeader (t2, 32765, 64, FILE_TEMP, 302, {{32765, 1, 0x0FULL}});
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = true;
    opts.fullSweep = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.count () == 3);
    vols.pinAllFds ();
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    DiskIoMonitor io;
    std::atomic<bool> hold{false};
    std::atomic<unsigned> refreshGen{0};
    WorkerPool workers (vols, disc, io, hold, refreshGen);

    /* Remove t1 first, commit, then re-add t1 so temp volume order flips (t2 before t1). */
    bool permChg = false;
    CHECK (::unlink (t1.c_str ()) == 0);
    CHECK (vols.rescanLiveVolumes (opts.volFilter, true, permChg));
    CHECK (vols.count () == 2);

    runBarrierTest (vols, files, disc, workers, opts, [&] () {
      writeVol (t1, 32766, DB_TEMPORARY_DATA_PURPOSE, 0x03);
      writeFileHeader (t1, 32766, 64, FILE_TEMP, 303, {{32766, 1, 0x0FULL}});
    });

    CHECK (vols.count () == 3);
    CHECK (files.find (0, 64) >= 0);
    CHECK (files.find (32765, 64) >= 0);
    CHECK (files.find (32766, 64) >= 0);
    std::printf ("PASS case (c): volume order changed during commitPending rescans cleanly\n");
  }
} // namespace

int main ()
{
  char tmpl[] = "/tmp/repro-p19.XXXXXX";
  char *d = ::mkdtemp (tmpl);
  CHECK (d != nullptr);
  const std::string dir (d);
  caseAddVolume (dir);
  caseRemoveVolume (dir);
  caseReorderVolume (dir);
  const std::string rm = "rm -rf " + dir;
  (void) std::system (rm.c_str ());
  std::printf ("ALL REPRO_P1_9 CHECKS PASSED\n");
  return 0;
}
