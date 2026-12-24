#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <atomic>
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
	  std::fprintf (stderr, "REPRO_SKIPPED_REUSE CHECK FAILED at line %d: %s\n", __LINE__, #cond);   \
	  std::abort ();                                                                                  \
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

  void writeVolWithStab (const std::string &path, INT16 volid, DKNSECTS nsect, uint64_t stabMask, bool truncateStab)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    REPRO_CHECK (fd >= 0);
    const off_t totalBytes = truncateStab ? static_cast<off_t> (kPgSz)
					  : (static_cast<off_t> (nsect) * kSectNPages * kPgSz);
    REPRO_CHECK (::ftruncate (fd, totalBytes) == 0);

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
    vhdr->boot_hfid = {{-1, -1}, -1};
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    if (!truncateStab)
      {
	std::memset (page.data (), 0, kPgSz);
	auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
	pr1->pageid = 1;
	pr1->volid = volid;
	pr1->ptype = PAGE_VOLBITMAP;
	std::memcpy (page.data () + prv, &stabMask, sizeof (stabMask));
	REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
      }
    ::close (fd);
  }

  void writeStabPage (const std::string &path, INT16 volid, uint64_t stabMask)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = volid;
    pr1->ptype = PAGE_VOLBITMAP;
    std::memcpy (page.data () + prv, &stabMask, sizeof (stabMask));
    const int fd = ::open (path.c_str (), O_RDWR);
    REPRO_CHECK (fd >= 0);
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeVolBase (const std::string &path, INT16 volid, unsigned char stabByte, bool truncateStab)
  {
    writeVolWithStab (path, volid, kNSect, stabByte, truncateStab);
  }

  void writeFileHeader (const std::string &path, INT16 volid, PAGEID pageid, FILE_TYPE ftype,
			int64_t timeCreation, const std::vector<SectSpec> &sects, int64_t lsaPage = 0)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = (lsaPage > 0) ? 32 : 0;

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
    REPRO_CHECK (fd >= 0);
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void runCaseFreeListReuse (const std::string &dir)
  {
    const std::string v0 = dir + "/c1_v0";
    const std::string v1 = dir + "/c1_v1";
    const std::string vinf = dir + "/c1_vinf";

    /* Initial: vol 0 has F (0|64, FILE_HEAP) owning vol 0 sect 1 and vol 1 sect 1. */
    writeVolBase (v0, 0, 0x03, false);
    writeVolBase (v1, 1, 0x03, false);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}, {1, 1, 0x0FULL}});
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
    REPRO_CHECK (vols.at (0).read ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).read ().owner[1] == 0);

    /* Drop F on vol 0 (sect 1 cleared), add G (0|128, FILE_BTREE) on vol 0 sect 2,
     * and break vol 1 stab read so vol 1 becomes refreshSkipped. */
    writeVolBase (v0, 0, 0x05, false); // sect 0 and sect 2 reserved; sect 1 freed
    writeFileHeader (v0, 0, 128, FILE_BTREE, 200, {{0, 2, 0x03ULL}});
    writeVolBase (v1, 1, 0x03, true); // stab page 1 past EOF -> refreshSkipped

    bool ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    REPRO_CHECK (disc.lastRefreshIoFailVol () == 1);
    REPRO_CHECK (files.writeAt (0).vfid.volid == 0);
    REPRO_CHECK (files.writeAt (0).vfid.fileid == 128);
    REPRO_CHECK (files.writeAt (0).ftype == FILE_BTREE);
    REPRO_CHECK (vols.at (0).write ().owner[2] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == -1);

    /* Restore vol 1 with sect 1 freed and verify ownership stays clean. */
    writeVolBase (v1, 1, 0x01, false);
    ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (!ioErr);
    REPRO_CHECK (vols.at (0).write ().owner[2] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == -1);
  }

  void runCaseIdentityChanged (const std::string &dir)
  {
    const std::string v0 = dir + "/c2_v0";
    const std::string v1 = dir + "/c2_v1";
    const std::string vinf = dir + "/c2_vinf";

    /* Initial: vol 0 has F (0|64, FILE_HEAP) owning vol 0 sect 1 and vol 1 sect 1. */
    writeVolBase (v0, 0, 0x03, false);
    writeVolBase (v1, 1, 0x03, false);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}, {1, 1, 0x0FULL}});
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
    REPRO_CHECK (vols.at (0).read ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).read ().owner[1] == 0);

    /* Replace 0|64 in-place with a different file (FILE_BTREE, new time_creation, vol 0 sect 1 only)
     * while vol 1 fails readSectorTable(). */
    writeFileHeader (v0, 0, 64, FILE_BTREE, 999, {{0, 1, 0x03ULL}});
    writeVolBase (v1, 1, 0x03, true);

    bool ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    REPRO_CHECK (disc.lastRefreshIoFailVol () == 1);
    REPRO_CHECK (files.writeAt (0).ftype == FILE_BTREE);
    REPRO_CHECK (vols.at (0).write ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == -1);
  }

  void runCaseIdentityChangedRecovery (const std::string &dir)
  {
    const std::string v0 = dir + "/c3_v0";
    const std::string v1 = dir + "/c3_v1";
    const std::string vinf = dir + "/c3_vinf";

    /* Initial: vol 0 has F (0|64, FILE_HEAP, lsaPage=10) owning vol 0 sect 1 (4p) and vol 1 sect 1 (4p). */
    writeVolBase (v0, 0, 0x03, false);
    writeVolBase (v1, 1, 0x03, false);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}, {1, 1, 0x0FULL}}, 10);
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
    REPRO_CHECK (vols.at (0).read ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).read ().owner[1] == 0);
    REPRO_CHECK (files.at (0).hdrLsa != 0);

    /* Replace 0|64 in-place with FILE_BTREE (lsaPage=20) owning vol 0 sect 1 (2p) and vol 1 sect 1 (5p)
     * while vol 1 fails readSectorTable(). */
    writeFileHeader (v0, 0, 64, FILE_BTREE, 999, {{0, 1, 0x03ULL}, {1, 1, 0x1FULL}}, 20);
    writeVolBase (v1, 1, 0x03, true);

    bool ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    REPRO_CHECK (disc.lastRefreshIoFailVol () == 1);
    REPRO_CHECK (files.writeAt (0).ftype == FILE_BTREE);
    REPRO_CHECK (vols.at (0).write ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == -1);
    REPRO_CHECK (files.writeAt (0).hdrLsa == 0);

    /* Restore vol 1 without modifying 0|64 (same LSA 20); hdrLsa == 0 must force a re-walk. */
    writeVolBase (v1, 1, 0x03, false);
    ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (!ioErr);
    REPRO_CHECK (vols.at (0).write ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).write ().alloc[1] == 5);
    REPRO_CHECK (files.writeAt (0).sectorsSeen == 2);
    REPRO_CHECK (files.writeAt (0).allocPages == 7);
    REPRO_CHECK (files.writeAt (0).hdrLsa != 0);
  }

  void runCaseFreeListReuseRecovery (const std::string &dir)
  {
    const std::string v0 = dir + "/c4_v0";
    const std::string v1 = dir + "/c4_v1";
    const std::string vinf = dir + "/c4_vinf";

    /* Initial: vol 0 has F (0|64, FILE_HEAP, lsaPage=10) owning vol 0 sect 1 (4p) and vol 1 sect 1 (4p). */
    writeVolBase (v0, 0, 0x03, false);
    writeVolBase (v1, 1, 0x03, false);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}, {1, 1, 0x0FULL}}, 10);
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
    REPRO_CHECK (files.at (0).hdrLsa != 0);

    /* Drop 0|64 on vol 0, add new 0|128 (FILE_BTREE, lsaPage=30) owning vol 0 sect 2 (2p) and vol 1 sect 1 (3p)
     * while vol 1 fails readSectorTable(). */
    writeVolBase (v0, 0, 0x05, false);
    writeFileHeader (v0, 0, 128, FILE_BTREE, 200, {{0, 2, 0x03ULL}, {1, 1, 0x07ULL}}, 30);
    writeVolBase (v1, 1, 0x03, true);

    bool ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    REPRO_CHECK (files.writeAt (0).vfid.fileid == 128);
    REPRO_CHECK (vols.at (1).write ().owner[1] == -1);
    REPRO_CHECK (files.writeAt (0).hdrLsa == 0);

    /* Restore vol 1 without modifying 0|128 (same LSA 30); hdrLsa == 0 must force a re-walk. */
    writeVolBase (v1, 1, 0x03, false);
    ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (!ioErr);
    REPRO_CHECK (vols.at (0).write ().owner[2] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).write ().alloc[1] == 3);
    REPRO_CHECK (files.writeAt (0).sectorsSeen == 2);
    REPRO_CHECK (files.writeAt (0).allocPages == 5);
    REPRO_CHECK (files.writeAt (0).hdrLsa != 0);
  }

  void runCaseConsecutiveSkipShrinkDelete (const std::string &dir)
  {
    const std::string v0 = dir + "/c5_v0";
    const std::string v1 = dir + "/c5_v1";
    const std::string vinf = dir + "/c5_vinf";

    /* Initial: vol 0 has F (0|64, FILE_HEAP, lsaPage=10) owning vol 0 sect 1 and vol 1 sect 1. */
    writeVolBase (v0, 0, 0x03, false);
    writeVolBase (v1, 1, 0x03, false);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x0FULL}, {1, 1, 0x0FULL}}, 10);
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
    REPRO_CHECK (vols.at (0).read ().owner[1] == 0);
    REPRO_CHECK (vols.at (1).read ().owner[1] == 0);

    /* Refresh 1 (vol 1 skipped): F shrinks so f.sects no longer lists vol 1 sect 1,
     * while vol 1's preserved owner[1] still holds fi == 0. */
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 0x03ULL}}, 20);
    writeVolBase (v1, 1, 0x03, true);
    bool ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    REPRO_CHECK (files.writeAt (0).sects.size () == 1);
    REPRO_CHECK (vols.at (1).write ().owner[1] == 0);

    /* Refresh 2 (vol 1 still skipped): drop F (clear sect 1 on vol 0) and add G (0|128) on vol 0 sect 2.
     * The deferred single-pass sweep must clear vol 1 owner[1] even though f.sects no longer contained it. */
    writeVolBase (v0, 0, 0x05, false);
    writeFileHeader (v0, 0, 128, FILE_BTREE, 300, {{0, 2, 0x03ULL}}, 30);
    ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    REPRO_CHECK (files.writeAt (0).vfid.fileid == 128);
    REPRO_CHECK (vols.at (0).write ().owner[2] == 0);
    REPRO_CHECK (vols.at (1).write ().owner[1] == -1);
  }

  void runCaseBulkDelete (const std::string &dir)
  {
    const std::string v0 = dir + "/c6_v0";
    const std::string v1 = dir + "/c6_v1";
    const std::string vinf = dir + "/c6_vinf";
    constexpr DKNSECTS kBulkNSect = 40;
    constexpr int kDropCount = 32;
    constexpr int kKeepSect = 33;

    uint64_t allMask = 1ULL;
    for (int i = 1; i <= kKeepSect; i++)
      {
	allMask |= (1ULL << i);
      }
    writeVolWithStab (v0, 0, kBulkNSect, allMask, false);
    writeVolWithStab (v1, 1, kBulkNSect, allMask, false);
    for (int i = 1; i <= kKeepSect; i++)
      {
	writeFileHeader (v0, 0, i * kSectNPages, FILE_HEAP, 100 + i,
			 {{0, static_cast<DKNSECTS> (i), 0x03ULL}, {1, static_cast<DKNSECTS> (i), 0x03ULL}}, 10 + i);
      }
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
    REPRO_CHECK (files.count () == kKeepSect);
    const int survivorFi = files.find (0, kKeepSect * kSectNPages);
    REPRO_CHECK (survivorFi >= 0);

    /* Bulk-drop sectors 1..32 on vol 0 while keeping survivor sect 33 and breaking vol 1 stab. */
    const uint64_t keepMask = 1ULL | (1ULL << kKeepSect);
    writeStabPage (v0, 0, keepMask);
    writeVolWithStab (v1, 1, kBulkNSect, allMask, true);

    bool ioErr = false;
    REPRO_CHECK (disc.refresh (&ioErr));
    REPRO_CHECK (ioErr);
    for (int i = 1; i <= kDropCount; i++)
      {
	REPRO_CHECK (vols.at (0).write ().owner[static_cast<size_t> (i)] == -1);
	REPRO_CHECK (vols.at (1).write ().owner[static_cast<size_t> (i)] == -1);
      }
    REPRO_CHECK (vols.at (0).write ().owner[kKeepSect] == survivorFi);
    REPRO_CHECK (vols.at (1).write ().owner[kKeepSect] == survivorFi);
  }

  void runCaseStopDuringSweep (const std::string &dir)
  {
    const std::string v0 = dir + "/c7_v0";
    const std::string v1 = dir + "/c7_v1";
    const std::string vinf = dir + "/c7_vinf";
    constexpr DKNSECTS kVol0NSect = 40;
    constexpr DKNSECTS kVol1NSect = 16384; // sparse, 1 stab page, hits (s & 4095) == 0 checkpoints
    constexpr int kDropCount = 32;

    uint64_t mask = 1ULL;
    for (int i = 1; i <= kDropCount; i++)
      {
	mask |= (1ULL << i);
      }
    writeVolWithStab (v0, 0, kVol0NSect, mask, false);
    writeVolWithStab (v1, 1, kVol1NSect, mask, false);
    for (int i = 1; i <= kDropCount; i++)
      {
	writeFileHeader (v0, 0, i * kSectNPages, FILE_HEAP, 200 + i,
			 {{0, static_cast<DKNSECTS> (i), 0x03ULL}, {1, static_cast<DKNSECTS> (i), 0x03ULL}}, 50 + i);
      }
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
    REPRO_CHECK (files.count () == kDropCount);

    const std::vector<int> origReadV0 = vols.at (0).read ().owner;
    const std::vector<int> origReadV1 = vols.at (1).read ().owner;
    const int origFileCount = files.count ();

    /* Drop all 32 files on vol 0 and break vol 1 stab. */
    writeVolWithStab (v0, 0, kVol0NSect, 1ULL, false);
    writeVolWithStab (v1, 1, kVol1NSect, mask, true);

    auto prepareAllShadows = [&] () {
      for (int vi = 0; vi < vols.count (); vi++)
	{
	  bool created = false;
	  REPRO_CHECK (vols.at (vi).prepareShadowBuffers (created));
	}
      REPRO_CHECK (files.prepareShadow ());
    };
    auto discardAllShadows = [&] () {
      files.useReadAsWrite ();
      for (int vi = 0; vi < vols.count (); vi++)
	{
	  vols.at (vi).useReadAsWrite ();
	}
    };
    auto assertReadUnchanged = [&] () {
      REPRO_CHECK (vols.at (0).read ().owner == origReadV0);
      REPRO_CHECK (vols.at (1).read ().owner == origReadV1);
      REPRO_CHECK (files.count () == origFileCount);
      for (int i = 0; i < origFileCount; i++)
	{
	  REPRO_CHECK (!files.at (i).isTombstone ());
	}
    };

    /* (a) Pre-set stop flag: refresh() returns false and shadow discard leaves read side untouched. */
    {
      prepareAllShadows ();
      std::atomic<bool> stop{true};
      bool ioErr = false;
      REPRO_CHECK (!disc.refresh (&ioErr, &stop));
      discardAllShadows ();
      assertReadUnchanged ();
    }

    /* (b) Concurrent stop during shadow refresh on sparse 16384-sector skipped volume. */
    {
      prepareAllShadows ();
      std::atomic<bool> stop{false};
      std::thread stopper ([&stop] () { stop.store (true, std::memory_order_release); });
      bool ioErr = false;
      (void) disc.refresh (&ioErr, &stop);
      stopper.join ();
      discardAllShadows ();
      assertReadUnchanged ();
    }
  }
} // namespace

int main ()
{
  const std::string dir = "/tmp/volmap_repro_skipreuse_" + std::to_string (getpid ());
  (void) std::system (("rm -rf " + dir).c_str ());
  REPRO_CHECK (mkdir (dir.c_str (), 0755) == 0);

  runCaseFreeListReuse (dir);
  runCaseIdentityChanged (dir);
  runCaseIdentityChangedRecovery (dir);
  runCaseFreeListReuseRecovery (dir);
  runCaseConsecutiveSkipShrinkDelete (dir);
  runCaseBulkDelete (dir);
  runCaseStopDuringSweep (dir);

  (void) std::system (("rm -rf " + dir).c_str ());
  std::printf ("  ok   repro_skipped_reuse: reuse, recovery, shrink-delete, bulk-delete, and stop verified\n");
  return 0;
}
