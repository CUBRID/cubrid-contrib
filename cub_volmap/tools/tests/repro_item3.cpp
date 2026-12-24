#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define REPRO_CHECK(cond)                                                                                 \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO3 CHECK FAILED at line %d: %s\n", __LINE__, #cond);                \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  void writeVol (const std::string &path, INT16 volid, DKNSECTS nsect, DKNSECTS physSects,
		 bool goodStab, bool withHeapFile)
  {
    const int pgsz = 16384;
    const int prv = userAreaOffset ();
    std::vector<char> page (pgsz, 0);

    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    REPRO_CHECK (fd >= 0);
    const off_t totalBytes = goodStab ? (static_cast<off_t> (physSects) * kSectNPages * pgsz)
				      : (static_cast<off_t> ((physSects - 1) * kSectNPages + 3) * pgsz);
    REPRO_CHECK (::ftruncate (fd, totalBytes) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = pgsz;
    vhdr->volid = volid;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = nsect;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = goodStab ? 1 : (physSects * kSectNPages - 10);
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{-1, -1}, -1};
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, 0) == pgsz);

    if (goodStab)
      {
	std::memset (page.data (), 0, pgsz);
	auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
	pr1->pageid = 1;
	pr1->volid = volid;
	pr1->ptype = PAGE_VOLBITMAP;
	page[prv] = 0x03;
	REPRO_CHECK (::pwrite (fd, page.data (), pgsz, pgsz) == pgsz);
      }

    if (withHeapFile)
      {
	std::memset (page.data (), 0, pgsz);
	auto *pr64 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
	pr64->pageid = 64;
	pr64->volid = volid;
	pr64->ptype = PAGE_FTAB;
	auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
	std::memset (fh, 0, sizeof (*fh));
	fh->type = FILE_HEAP;
	fh->self = {64, volid};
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
	item->vsid = {1, volid};
	item->page_bitmap = 0x0FULL;
	REPRO_CHECK (::pwrite (fd, page.data (), pgsz, static_cast<off_t> (64) * pgsz) == pgsz);
      }
    ::close (fd);
  }
} // namespace

int main ()
{
  const std::string dir = "/tmp/volmap_repro3_" + std::to_string (getpid ());
  (void) std::system (("rm -rf " + dir).c_str ());
  REPRO_CHECK (mkdir (dir.c_str (), 0755) == 0);

  const std::string v0 = dir + "/db";
  const std::string v1 = dir + "/db_x001";
  const std::string vinf = dir + "/db_vinf";
  writeVol (v0, 0, 2, 2, true, false);
  writeVol (v1, 1, 2, 2, true, true);
  {
    FILE *fp = std::fopen (vinf.c_str (), "w");
    REPRO_CHECK (fp != nullptr);
    std::fprintf (fp, "0 %s\n1 %s\n", v0.c_str (), v1.c_str ());
    std::fclose (fp);
  }

  Options opts;
  opts.dbArg = vinf;
  opts.noTracker = true;
  opts.fullSweep = true;

  VolumeRepository vols;
  REPRO_CHECK (vols.resolveAndOpen (opts));
  vols.pinAllFds ();
  FileRegistry files;
  FileDiscovery disc (vols, files, true, true);
  REPRO_CHECK (disc.discoverAll ());
  REPRO_CHECK (files.count () == 1);
  REPRO_CHECK (vols.at (1).read ().owner[1] == 0);

  for (int i = 0; i < vols.count (); i++)
    {
      bool cr = false;
      REPRO_CHECK (vols.at (i).prepareShadowBuffers (cr));
    }
  REPRO_CHECK (files.prepareShadow ());

  /* vol1 grows + stab read fails + file header unreadable; vol0 gains a new file on sect 1. */
  writeVol (v1, 1, 4, 4, false, false);
  writeVol (v0, 0, 2, 2, true, true);

  bool ioErr = false;
  REPRO_CHECK (disc.refresh (&ioErr));
  REPRO_CHECK (ioErr);
  REPRO_CHECK (disc.lastRefreshIoFailVol () == 1);
  REPRO_CHECK (vols.at (1).nSectTotal () == 2);
  REPRO_CHECK (vols.at (1).writeNSectTotal () == 2);
  REPRO_CHECK (vols.at (1).read ().stab.size () == 2);
  REPRO_CHECK (vols.at (1).write ().stab.size () == 2);
  REPRO_CHECK (vols.at (1).write ().owner[1] == 0);
  REPRO_CHECK (!files.writeAt (0).isTombstone ());
  REPRO_CHECK (files.writeAt (0).vfid.volid == 1);

  files.commitShadow ();
  for (int i = 0; i < vols.count (); i++)
    {
      vols.at (i).commitShadowBuffers ();
    }
  const int rfi = vols.at (1).read ().owner[1];
  REPRO_CHECK (rfi == 0);
  REPRO_CHECK (!files.at (rfi).isTombstone ());
  REPRO_CHECK (files.at (rfi).vfid.volid == 1);
  REPRO_CHECK (vols.at (0).read ().owner[1] == 1);
  REPRO_CHECK (files.at (1).vfid.volid == 0);

  (void) std::system (("rm -rf " + dir).c_str ());
  std::printf ("  ok   repro_item3: skipped-volume shadow size and file ownership preserved\n");
  return 0;
}
