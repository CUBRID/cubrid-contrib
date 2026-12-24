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

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO_P1_6 CHECK FAILED at line %d: %s\n", __LINE__, #cond);            \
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

  void writeVolWithStab (const std::string &path, INT16 volid, DKNSECTS nsect, uint64_t stabMask,
			 PAGEID bootFileId = -1, INT16 bootVolId = -1)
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
    vhdr->boot_hfid = {{bootFileId, bootVolId}, bootFileId};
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

  void writeHeaderAndStab (const std::string &path, INT16 volid, DKNSECTS nsect, uint64_t stabMask)
  {
    const int prv = userAreaOffset ();
    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::ftruncate (fd, static_cast<off_t> (nsect) * kSectNPages * kPgSz) == 0);

    std::vector<char> page (kPgSz, 0);
    CHECK (::pread (fd, page.data (), kPgSz, 0) == kPgSz);
    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    vhdr->nsect_total = nsect;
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
			int64_t timeCreation, const std::vector<SectSpec> &sects, int64_t lsaPage = 10,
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

  void writeTrackerPage (const std::string &path, INT16 volid, PAGEID pageid,
			 const std::vector<TrackSpec> &items, int64_t lsaPage = 20)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 16;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv);
    ext->max_size = static_cast<int> (items.size ());
    ext->size_of_item = static_cast<INT16> (sizeof (TrackSpec));
    ext->n_items = static_cast<int> (items.size ());
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    std::memcpy (page.data () + prv + alignedHdr, items.data (), items.size () * sizeof (TrackSpec));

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

  void caseMissingVolArrival (const std::string &dir)
  {
    const std::string v0 = dir + "/a_v0";
    const std::string v1 = dir + "/a_v1";
    const std::string vinf = dir + "/a_vinf";

    writeVolWithStab (v0, 0, 3, 0x03);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}, {1, 1, 0x0FULL}}, 50);
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    CHECK (disc.discoverAll ());
    CHECK (files.count () == 1);
    CHECK (files[0].hdrLsa == 0);
    CHECK (files[0].sectorsSeen == 1);

    /* Now vol 1 arrives and vinf lists it. */
    writeVolWithStab (v1, 1, 3, 0x03);
    writeVinf (vinf, {{0, v0}, {1, v1}});
    bool permChg = false;
    CHECK (vols.rescanLiveVolumes (opts.volFilter, true, permChg));
    disc.syncVolumeList ();
    CHECK (vols.count () == 2);

    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshWalked () == 1);
    CHECK (disc.lastRefreshCached () == 0);
    CHECK (files[0].hdrLsa != 0);
    CHECK (files[0].sectorsSeen == 2);
    CHECK (vols.findByVolId (1)->read ().owner[1] == 0);
    std::printf ("PASS case (a): missing volume arrival re-walks hdrLsa==0 and claims sector\n");
  }

  void caseLiveExtendedVol (const std::string &dir)
  {
    const std::string v0 = dir + "/b_v0";
    const std::string vinf = dir + "/b_vinf";

    /* Initially vol 0 has only 3 sectors (0..2), file claims sector 3 (not yet visible). */
    writeVolWithStab (v0, 0, 3, 0x03);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 200, {{0, 1, 0x0FULL}, {0, 3, 0x03ULL}}, 60);
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    CHECK (disc.discoverAll ());
    CHECK (files.count () == 1);
    CHECK (files[0].hdrLsa == 0);
    CHECK (files[0].sectorsSeen == 1);

    /* Refresh before extension: must re-walk (hdrLsa == 0). */
    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshWalked () == 1);
    CHECK (files[0].hdrLsa == 0);

    /* Extend vol 0 to 5 sectors with sector 3 reserved. */
    writeHeaderAndStab (v0, 0, 5, 0x0B);
    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshWalked () == 1);
    CHECK (files[0].hdrLsa != 0);
    CHECK (files[0].sectorsSeen == 2);
    CHECK (vols.findByVolId (0)->read ().owner[3] == 0);
    std::printf ("PASS case (b): live-extended volume re-walks hdrLsa==0 and claims new sector\n");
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

  void caseTrackerSkippedItemAndSync (const std::string &dir)
  {
    const std::string v0 = dir + "/c_v0";
    const std::string v1 = dir + "/c_v1";
    const std::string vinf = dir + "/c_vinf";

    /* Boot heap header at (0,64) -> data page (0,65) -> names tracker (0,128) -> tracker page (0,129). */
    writeVolWithStab (v0, 0, 4, 0x07, 64, 0);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 299, {{0, 1, 0x03ULL}}, 65);
    writeBootHeapPage (v0, 0, 65, {128, 0});
    writeFileHeader (v0, 0, 128, FILE_TRACKER, 300, {{0, 2, 0x03ULL}}, 70, {129, 0});
    writeTrackerPage (v0, 0, 129,
		      {
			{64, 0, FILE_HEAP, 0, {0}},
			{128, 0, FILE_TRACKER, 0, {0}},
			{64, 1, FILE_HEAP, 0, {0}},
		      },
		      80);
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = false;
    opts.fullSweep = true;

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, false, true);
    CHECK (disc.discoverAll ());
    if (disc.trackerState () != 1)
      {
	std::fprintf (stderr, "trackerState=%d why=%s\n", disc.trackerState (), disc.trackerWhy ().c_str ());
      }
    CHECK (disc.trackerState () == 1);

    /* Next refresh MUST re-walk tracker because item (1,64) was on missing volume. */
    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshTrackerWalked ());
    CHECK (disc.trackerState () == 1);

    /* Now vol 1 arrives with valid file (1,64); syncVolumeList invalidates tracker cache. */
    writeVolWithStab (v1, 1, 3, 0x03);
    writeFileHeader (v1, 1, 64, FILE_HEAP, 301, {{1, 1, 0x0FULL}}, 90);
    writeVinf (vinf, {{0, v0}, {1, v1}});
    bool permChg = false;
    CHECK (vols.rescanLiveVolumes (opts.volFilter, true, permChg));
    disc.syncVolumeList ();
    CHECK (vols.count () == 2);

    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshTrackerWalked ());
    CHECK (files.writeFind (1, 64) >= 0);

    /* Now that all items succeeded, next refresh hits tracker cache. */
    CHECK (disc.refresh ());
    CHECK (!disc.lastRefreshTrackerWalked ());

    /* Explicitly calling syncVolumeList() must invalidate tracker cache again. */
    disc.syncVolumeList ();
    CHECK (disc.refresh ());
    CHECK (disc.lastRefreshTrackerWalked ());
    std::printf ("PASS case (c)/(d): skipped tracker item and syncVolumeList invalidate tracker cache\n");
  }
} // namespace

int main ()
{
  char tmpl[] = "/tmp/repro-p16.XXXXXX";
  char *d = ::mkdtemp (tmpl);
  CHECK (d != nullptr);
  const std::string dir (d);
  caseMissingVolArrival (dir);
  caseLiveExtendedVol (dir);
  caseTrackerSkippedItemAndSync (dir);
  const std::string rm = "rm -rf " + dir;
  (void) std::system (rm.c_str ());
  std::printf ("ALL REPRO_P1_6 CHECKS PASSED\n");
  return 0;
}
