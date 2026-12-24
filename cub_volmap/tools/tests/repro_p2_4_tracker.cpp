#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO_P2_4 CHECK FAILED at line %d: %s\n", __LINE__, #cond);            \
	  std::exit (1);                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;

  struct SectSpec
  {
    INT16 volid;
    DKNSECTS sectid;
    uint64_t bitmap;
  };

  struct TrackSpec
  {
    INT32 fileid;
    INT16 volid;
    INT16 type;
    unsigned char isMarkedDeleted;
    unsigned char pad[7];
  };
  static_assert (sizeof (TrackSpec) == 16, "TrackSpec size");

  void writeVol (const std::string &path, INT16 volid, DKNSECTS nsect, uint64_t stabMask, PAGEID bootFileId)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK (fd >= 0);
    CHECK (::ftruncate (fd, static_cast<off_t> (nsect) * kSectNPages * kPgSz) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = kPgSz;
    vhdr->volid = volid;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = nsect;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{bootFileId, volid}, bootFileId};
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
			int64_t timeCreation, const std::vector<SectSpec> &sects, int64_t lsaPage,
			VPID stickyFirst = {-1, -1})
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 32;

    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
    std::memset (fh, 0, sizeof (*fh));
    fh->type = ftype;
    fh->self = {pageid, volid};
    fh->time_creation = timeCreation;
    fh->vpid_sticky_first = stickyFirst;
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

  void writeBootHeapPage (const std::string &path, INT16 volid, PAGEID pageid, VFID trackerVfid)
  {
    const int prv = userAreaOffset ();
    const int userSz = VolumeLayoutDetector::userAreaSize (VolumeLayout::V114Plus, kPgSz);
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_HEAP;
    auto *sph = reinterpret_cast<SPAGE_HEADER *> (page.data () + prv);
    sph->num_slots = 2;
    auto *slot1 = reinterpret_cast<SPAGE_SLOT *> (page.data () + prv + userSz - sizeof (SPAGE_SLOT)) - 1;
    slot1->record_type = REC_HOME;
    slot1->record_length = sizeof (VFID);
    slot1->offset_to_record = 128;
    std::memcpy (page.data () + prv + 128, &trackerVfid, sizeof (trackerVfid));
    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeTrackerPage (const std::string &path, INT16 volid, PAGEID pageid,
			 const std::vector<TrackSpec> &items, int64_t lsaPage, int pflag, int overrideNItems)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->pflag = static_cast<unsigned short> (pflag);
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 16;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv);
    ext->max_size = static_cast<int> (items.size ());
    ext->size_of_item = static_cast<INT16> (sizeof (TrackSpec));
    ext->n_items = static_cast<INT16> ((overrideNItems >= 0) ? overrideNItems : static_cast<int> (items.size ()));
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    std::memcpy (page.data () + prv + alignedHdr, items.data (), items.size () * sizeof (TrackSpec));

    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeVinf (const std::string &path, const std::string &v0)
  {
    FILE *fp = std::fopen (path.c_str (), "w");
    CHECK (fp != nullptr);
    std::fprintf (fp, "0 %s\n", v0.c_str ());
    std::fclose (fp);
  }

  void caseTdeTracker (const std::string &dir)
  {
    const std::string v0 = dir + "/tde_v0";
    const std::string vinf = dir + "/tde_vinf";
    writeVol (v0, 0, 5, 0x0F, 64);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x03ULL}}, 10);
    writeBootHeapPage (v0, 0, 65, {128, 0});
    writeFileHeader (v0, 0, 128, FILE_TRACKER, 101, {{0, 2, 0x03ULL}}, 11, {129, 0});
    writeFileHeader (v0, 0, 192, FILE_HEAP, 102, {{0, 3, 0x0FULL}}, 12);
    /* Encrypted tracker page (pflag = 0x1): MUST NOT be parsed! */
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, FILE_HEAP, 0, {0}}}, 50, 0x1, -1);
    writeVinf (vinf, v0);

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = false;
    opts.fullSweep = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, false, true);
    CHECK (disc.discoverAll ());
    CHECK (disc.trackerState () == -1);
    CHECK (disc.trackerWhy ().find ("TDE") != std::string::npos);
    std::printf ("PASS case (a): TDE-encrypted tracker page rejected (%s)\n", disc.trackerWhy ().c_str ());
  }

  void caseUserSizeClamp (const std::string &dir, const char *tag, int bogusNItems)
  {
    const std::string v0 = dir + "/" + tag + "_v0";
    const std::string vinf = dir + "/" + tag + "_vinf";
    writeVol (v0, 0, 5, 0x0F, 64);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 200, {{0, 1, 0x03ULL}}, 20);
    writeBootHeapPage (v0, 0, 65, {128, 0});
    writeFileHeader (v0, 0, 128, FILE_TRACKER, 201, {{0, 2, 0x03ULL}}, 21, {129, 0});
    writeFileHeader (v0, 0, 192, FILE_HEAP, 202, {{0, 3, 0x0FULL}}, 22);
    writeTrackerPage (v0, 0, 129,
		      {
			{64, 0, FILE_HEAP, 0, {0}},
			{128, 0, FILE_TRACKER, 0, {0}},
			{192, 0, FILE_HEAP, 0, {0}},
		      },
		      60, 0, bogusNItems);
    writeVinf (vinf, v0);

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = false;
    opts.fullSweep = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, false, true);
    CHECK (disc.discoverAll ());
    /* Must clamp n_items to userSize(), register the valid in-bounds item (0, 192), and NOT crash/OOB! */
    CHECK (disc.trackerState () == 1);
    const int idx = files.find (0, 192);
    CHECK (idx >= 0);
    CHECK (files[idx].tracked == 1);
    /* Clamped page must not be cached as complete: next refresh re-walks tracker. */
    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshTrackerWalked ());
    std::printf ("PASS case (b) %s: n_items=%d clamped to userSize without OOB\n", tag, bogusNItems);
  }

  void caseIsStopped (const std::string &dir)
  {
    const std::string v0 = dir + "/stop_v0";
    const std::string vinf = dir + "/stop_vinf";
    writeVol (v0, 0, 5, 0x0F, 64);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 300, {{0, 1, 0x03ULL}}, 30);
    writeBootHeapPage (v0, 0, 65, {128, 0});
    writeFileHeader (v0, 0, 128, FILE_TRACKER, 301, {{0, 2, 0x03ULL}}, 31, {129, 0});
    writeFileHeader (v0, 0, 192, FILE_HEAP, 302, {{0, 3, 0x0FULL}}, 32);
    writeTrackerPage (v0, 0, 129,
		      {
			{64, 0, FILE_HEAP, 0, {0}},
			{128, 0, FILE_TRACKER, 0, {0}},
			{192, 0, FILE_HEAP, 0, {0}},
		      },
		      70, 0, -1);
    writeVinf (vinf, v0);

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = false;
    opts.fullSweep = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, false, true);
    CHECK (disc.discoverAll ());
    CHECK (disc.trackerState () == 1);

    /* With stopFlag set, refresh() (including walkTracker cache-hit check) must return false immediately. */
    std::atomic<bool> stop{true};
    bool ioErr = false;
    CHECK (!disc.refresh (&ioErr, &stop));
    std::printf ("PASS case (c): walkTracker aborts promptly when stopFlag is set\n");
  }
} // namespace

int main ()
{
  char tmpl[] = "/tmp/repro-p24.XXXXXX";
  char *d = ::mkdtemp (tmpl);
  CHECK (d != nullptr);
  const std::string dir (d);
  caseTdeTracker (dir);
  caseUserSizeClamp (dir, "clamp_overflow", INT16_MAX);
  const int prv = userAreaOffset ();
  const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
  const int exactMax = (kPgSz - prv - alignedHdr) / static_cast<int> (sizeof (TrackSpec));
  caseUserSizeClamp (dir, "clamp_watermark", exactMax); // hits 8-byte watermark beyond userSize()
  caseIsStopped (dir);
  const std::string rm = "rm -rf " + dir;
  (void) std::system (rm.c_str ());
  std::printf ("ALL REPRO_P2_4 CHECKS PASSED\n");
  return 0;
}
