#include "core/FormatUtil.hpp"
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
#include "tui/DrilldownOverlay.hpp"
#include "tui/GridWindow.hpp"
#include "tui/PreviewPanel.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define REPRO_CHECK(cond)                                                                                 \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO1 CHECK FAILED at line %d: %s\n", __LINE__, #cond);                \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  void writeSynth (const std::string &path)
  {
    const int pgsz = 16384;
    const int prv = userAreaOffset ();
    const off_t truncBytes = static_cast<off_t> (67) * pgsz;
    std::vector<char> page (pgsz, 0);

    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    REPRO_CHECK (fd >= 0);
    REPRO_CHECK (::ftruncate (fd, truncBytes) == 0);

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

    /* Sector table page 1: mark sector 0 and 1 reserved (0x03). */
    std::memset (page.data (), 0, pgsz);
    page[prv] = 0x03;
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, pgsz) == pgsz);

    /* Page 64: FILE_HEADER (PAGE_FTAB) owning sector 1 with bitmap 0x0F (pages 64..67). */
    std::memset (page.data (), 0, pgsz);
    auto *pr64 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr64->pageid = 64;
    pr64->volid = 0;
    pr64->ptype = PAGE_FTAB;
    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
    std::memset (fh, 0, sizeof (*fh));
    fh->type = FILE_HEAP;
    fh->self = {64, 0};
    fh->n_sector_total = 1;
    fh->n_page_total = 4;
    fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv + sizeof (FILE_HEADER));
    std::memset (ext, 0, sizeof (*ext));
    ext->max_size = 1;
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->n_items = 1;
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    auto *item = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
    item->vsid = {1, 0};
    item->page_bitmap = 0x0FULL; /* pages 64, 65, 66, 67 allocated; 68 unallocated */
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, static_cast<off_t> (64) * pgsz) == pgsz);

    /* Page 65: TDE encrypted PAGE_HEAP. */
    std::memset (page.data (), 0, pgsz);
    auto *pr65 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr65->pageid = 65;
    pr65->volid = 0;
    pr65->ptype = PAGE_HEAP;
    pr65->pflag = 1;
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, static_cast<off_t> (65) * pgsz) == pgsz);

    /* Page 66: corrupt SPAGE_HEADER. */
    std::memset (page.data (), 0, pgsz);
    auto *pr66 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr66->pageid = 66;
    pr66->volid = 0;
    pr66->ptype = PAGE_HEAP;
    auto *sp66 = reinterpret_cast<SPAGE_HEADER *> (page.data () + prv);
    sp66->num_slots = -5;
    REPRO_CHECK (::pwrite (fd, page.data (), pgsz, static_cast<off_t> (66) * pgsz) == pgsz);

    ::close (fd);
  }
} // namespace

int main ()
{
  const std::string tmp = "/tmp/volmap_repro1_" + std::to_string (getpid ()) + ".vol";
  const std::string cap = "/tmp/volmap_repro1_" + std::to_string (getpid ()) + ".out";
  writeSynth (tmp);

  Options opts;
  opts.dbArg = tmp;
  opts.noTracker = true;

  VolumeRepository vols;
  REPRO_CHECK (vols.resolveAndOpen (opts));
  vols.pinAllFds ();
  FileRegistry files;
  FileDiscovery disc (vols, files, true, true);
  disc.discoverAll ();
  RecordInspector insp (vols, files);
  BufferPoolSnapshot bufmap;

  Volume &vol = vols.at (0);
  PreviewPanel sectPanel, pagePanel;
  sectPanel.ensure (4, 56);
  pagePanel.ensure (6, 56);
  GridWindow sectGrid, pageGrid;
  DrilldownOverlay overlay;
  const std::string info = "test info";

  const int savedStdout = ::dup (STDOUT_FILENO);
  REPRO_CHECK (savedStdout >= 0);
  FILE *fp = std::freopen (cap.c_str (), "w+b", stdout);
  REPRO_CHECK (fp != nullptr);

  const long pages[5] = {64, 65, 66, 67, 68};
  for (int i = 0; i < 5; i++)
    {
      DrilldownOverlay::DrawParams dp{
	vol, sectPanel, pagePanel, insp, bufmap, false, false, true,
	1, pages[i], 0, 3, 140, 48, 0, 0, info, false, 60, 64, 64, 16, sectGrid, pageGrid};
      overlay.draw (dp);
    }
  std::fflush (stdout);
  REPRO_CHECK (::dup2 (savedStdout, STDOUT_FILENO) >= 0);
  ::close (savedStdout);

  FILE *rfp = std::fopen (cap.c_str (), "rb");
  REPRO_CHECK (rfp != nullptr);
  std::string out;
  char buf[4096];
  size_t nr = 0;
  while ((nr = std::fread (buf, 1, sizeof (buf), rfp)) > 0)
    {
      out.append (buf, nr);
    }
  std::fclose (rfp);

  const char *want[5] = {
    "slots n/a - ftab page",
    "slots n/a - TDE encrypted",
    "slots CORRUPT (bad SPAGE_HEADER)",
    "slots n/a - read failed",
    "slots 0 (unallocated)"};
  for (const char *w : want)
    {
      REPRO_CHECK (out.find (w) != std::string::npos);
    }

  signed char pc = -1;
  REPRO_CHECK (FileTypeInfo::pageTypeTag (PAGE_OOS, pc) == "oos" && pc == 4);
  REPRO_CHECK (FileTypeInfo::pageTypeTag (PAGE_LOG, pc) == "log" && pc == -1);
  REPRO_CHECK (FileTypeInfo::pageTypeTag (PAGE_UNKNOWN, pc) == "unknown(0)" && pc == -1);
  REPRO_CHECK (FileTypeInfo::pageTypeTag (15, pc) == "unknown(15)" && pc == -1);
  REPRO_CHECK (FileTypeInfo::pageTypeTag (255, pc) == "unknown(255)" && pc == -1);
  REPRO_CHECK (FileTypeInfo::pageTypeTag (-1, pc) == "unknown(-1)" && pc == -1);

  ::unlink (tmp.c_str ());
  ::unlink (cap.c_str ());
  std::printf ("  ok   repro_item1: all 5 slots-box titles + unknown pageTypeTag values rendered cleanly\n");
  return 0;
}
