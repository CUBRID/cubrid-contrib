#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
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

#define REPRO_CHECK(cond)                                                                                 \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO4 CHECK FAILED at line %d: %s\n", __LINE__, #cond);                \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  void writeVol (const std::string &path, bool withFileHeader)
  {
    const int pgsz = 16384;
    const int prv = userAreaOffset ();
    std::vector<char> page (pgsz, 0);

    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    REPRO_CHECK (fd >= 0);
    REPRO_CHECK (::ftruncate (fd, static_cast<off_t> (2) * kSectNPages * pgsz) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = pgsz;
    vhdr->volid = 0;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = 2;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{-1, -1}, -1};
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, 0) == pgsz);

    std::memset (page.data (), 0, pgsz);
    page[prv] = 0x03;
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, pgsz) == pgsz);

    if (withFileHeader)
      {
	std::memset (page.data (), 0, pgsz);
	auto *pr64 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
	pr64->pageid = 64;
	pr64->volid = 0;
	pr64->ptype = PAGE_FTAB;
	auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
	fh->type = FILE_HEAP;
	fh->self = {64, 0};
	fh->n_sector_total = 1;
	fh->n_page_total = 4;
	fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
	auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv + sizeof (FILE_HEADER));
	ext->max_size = 1;
	ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
	ext->n_items = 1;
	ext->vpid_next = {-1, -1};
	const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
	auto *item = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
	item->vsid = {1, 0};
	item->page_bitmap = 0x0FULL;
	REPRO_CHECK (::pwrite (fd, page.data (), pgsz, static_cast<off_t> (64) * pgsz) == pgsz);
      }

    ::close (fd);
  }

  void testHealthyScanVisibility (const std::string &path)
  {
    writeVol (path, true);
    Options opts;
    opts.dbArg = path;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    REPRO_CHECK (vols.resolveAndOpen (opts));
    vols.pinAllFds ();
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    BufferPoolSnapshot bufmap;
    RecordInspector insp (vols, files);

    disc.beginProgressive ();
    REPRO_CHECK (disc.isScanActive ());
    REPRO_CHECK (vols.at (0).prepareProgressiveShadow ());
    REPRO_CHECK (files.prepareShadow ());

    const bool done = disc.stepProgressive (8192, true, true, false);
    REPRO_CHECK (done);
    REPRO_CHECK (disc.isScanActive ());
    REPRO_CHECK (vols.at (0).read ().owner[1] == -1);

    files.commitShadow ();
    vols.at (0).commitShadowBuffers ();
    disc.finishScan ();
    REPRO_CHECK (!disc.isScanActive ());
    REPRO_CHECK (vols.at (0).read ().owner[1] == 0);

    const DiagnosticReport repPost = DiagnosticsEngine::evaluate (opts, vols, files, bufmap, insp,
								  disc.sweepLeft (), disc.dupSectorClaims (),
								  disc.firstDupVol (), disc.firstDupSect ());
    REPRO_CHECK (repPost.findings.empty ());
  }

  void testUnownedPostScanAlert (const std::string &path)
  {
    writeVol (path, false);
    Options opts;
    opts.dbArg = path;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    REPRO_CHECK (vols.resolveAndOpen (opts));
    vols.pinAllFds ();
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    BufferPoolSnapshot bufmap;
    RecordInspector insp (vols, files);

    disc.beginProgressive ();
    REPRO_CHECK (disc.isScanActive ());
    REPRO_CHECK (vols.at (0).prepareProgressiveShadow ());
    REPRO_CHECK (files.prepareShadow ());

    bool done = false;
    for (int step = 0; step < 8 && !done; step++)
      {
	done = disc.stepProgressive (8192, true, true, false);
	REPRO_CHECK (disc.isScanActive ());
      }
    REPRO_CHECK (done);

    files.commitShadow ();
    vols.at (0).commitShadowBuffers ();
    disc.finishScan ();
    REPRO_CHECK (!disc.isScanActive ());

    const DiagnosticReport repPost = DiagnosticsEngine::evaluate (opts, vols, files, bufmap, insp,
								  disc.sweepLeft (), disc.dupSectorClaims (),
								  disc.firstDupVol (), disc.firstDupSect ());
    REPRO_CHECK (repPost.findings.size () == 1);
    REPRO_CHECK (repPost.findings[0].kind == "unknown_owner_sectors");
  }

  void testNestedResidencyLock (const std::string &path)
  {
    writeVol (path, true);
    Options opts;
    opts.dbArg = path;
    opts.residency = true;
    opts.noTracker = true;

    VolumeRepository vols;
    REPRO_CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    DiskIoMonitor io;
    std::atomic<bool> hold{false};
    std::atomic<unsigned> refreshGen{0};

    WorkerPool workers (vols, disc, io, hold, refreshGen);
    REPRO_CHECK (workers.start ());

    std::atomic<bool> stopPeer{false};
    std::thread peer ([&] () {
      while (!stopPeer.load (std::memory_order_relaxed))
	{
	  (void) workers.consumeNotice ();
	  workers.wakeWorkerA ();
	  std::this_thread::sleep_for (std::chrono::milliseconds (5));
	}
    });

    workers.beginUiRead ();
    workers.requestResidency (0);
    std::this_thread::sleep_for (std::chrono::milliseconds (320));
    workers.endUiRead ();

    bool resAvail = false;
    for (int i = 0; i < 60 && !resAvail; i++)
      {
	workers.beginUiRead ();
	resAvail = vols.at (0).residency ().available ();
	workers.endUiRead ();
	if (!resAvail)
	  {
	    std::this_thread::sleep_for (std::chrono::milliseconds (15));
	  }
      }
    stopPeer.store (true, std::memory_order_relaxed);
    peer.join ();
    workers.stop ();
    REPRO_CHECK (resAvail);
  }
} // namespace

int main ()
{
  const std::string p = "/tmp/volmap_repro4_" + std::to_string (getpid ()) + ".vol";
  testHealthyScanVisibility (p);
  testUnownedPostScanAlert (p);
  testNestedResidencyLock (p);
  ::unlink (p.c_str ());
  std::printf ("  ok   repro_item4: scan visibility, post-scan alert, and nested residency lock verified\n");
  return 0;
}
