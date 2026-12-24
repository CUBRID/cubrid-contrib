#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/VolumeRepository.hpp"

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
	  std::fprintf (stderr, "REPRO_P1_7 CHECK FAILED at line %d: %s\n", __LINE__, #cond);            \
	  std::exit (1);                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;
  constexpr DKNSECTS kNSect = 3;

  void writeChainedVol (const std::string &path, INT16 volid, INT16 nextVolId, const std::string &nextPath)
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
    vhdr->type = DB_PERMANENT_VOLTYPE;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = kNSect;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{-1, -1}, -1};
    vhdr->next_volid = nextVolId;

    /* Populate V114Plus var_fields so probeVolCreation() returns 1. */
    char *vf = vhdr->var_fields;
    int off = 0;
    vhdr->offset_to_vol_fullname = static_cast<INT16> (off);
    std::memcpy (vf + off, path.c_str (), path.size () + 1);
    off += static_cast<int> (path.size () + 1);

    vhdr->offset_to_next_vol_fullname = static_cast<INT16> (off);
    if (!nextPath.empty ())
      {
	std::memcpy (vf + off, nextPath.c_str (), nextPath.size () + 1);
	off += static_cast<int> (nextPath.size () + 1);
      }
    else
      {
	vf[off++] = '\0';
      }
    vhdr->offset_to_vol_remarks = static_cast<INT16> (off);
    vf[off++] = '\0';

    CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = volid;
    pr1->ptype = PAGE_VOLBITMAP;
    const uint64_t stabMask = 0x03ULL;
    std::memcpy (page.data () + prv, &stabMask, sizeof (stabMask));
    CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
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

  bool hasSkip (const VolumeRepository &vols, int volid)
  {
    for (const auto &sk : vols.skipped ())
      {
	if (!sk.fromTempScan && sk.listedVolId == volid)
	  {
	    return true;
	  }
      }
    return false;
  }

  bool hasBrokenNote (const VolumeRepository &vols, int volid)
  {
    const std::string pfx = "chain broken at vol " + std::to_string (volid) + ":";
    for (const auto &n : vols.chainNotes ())
      {
	if (n.compare (0, pfx.size (), pfx) == 0)
	  {
	    return true;
	  }
      }
    return false;
  }

  void caseNoVinfPartialRecovery (const std::string &dir)
  {
    const std::string v0 = dir + "/nv_db";
    const std::string v1 = dir + "/nv_db_x001";
    const std::string v2 = dir + "/nv_db_x002";

    writeChainedVol (v0, 0, 1, v1);

    Options opts;
    opts.dbArg = v0;
    opts.noTracker = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.count () == 1);
    CHECK (hasSkip (vols, 1));
    CHECK (hasBrokenNote (vols, 1));
    CHECK (!hasSkip (vols, 2));

    /* Vol 1 recovers, linking to missing vol 2. */
    writeChainedVol (v1, 1, 2, v2);
    bool permChg = false;
    CHECK (vols.rescanLiveVolumes (opts.volFilter, true, permChg));
    CHECK (vols.count () == 2);
    CHECK (!hasSkip (vols, 1));
    CHECK (!hasBrokenNote (vols, 1));
    CHECK (hasSkip (vols, 2));
    CHECK (hasBrokenNote (vols, 2));

    /* Rescan again: no duplicate skip or chain note for vol 2. */
    CHECK (!vols.rescanLiveVolumes (opts.volFilter, true, permChg));
    int skip2 = 0, note2 = 0;
    for (const auto &sk : vols.skipped ())
      {
	if (!sk.fromTempScan && sk.listedVolId == 2)
	  {
	    skip2++;
	  }
      }
    for (const auto &n : vols.chainNotes ())
      {
	if (n.compare (0, 21, "chain broken at vol 2") == 0)
	  {
	    note2++;
	  }
      }
    CHECK (skip2 == 1);
    CHECK (note2 == 1);
    std::printf ("PASS case (a): no-vinf partial recovery clears vol 1 and records vol 2 uniquely\n");
  }

  void caseVinfRescanSync (const std::string &dir)
  {
    const std::string v0 = dir + "/vf_v0";
    const std::string v1 = dir + "/vf_v1_missing";
    const std::string v2 = dir + "/vf_v2";
    const std::string vinf = dir + "/vf_vinf";

    writeChainedVol (v0, 0, -1, "");
    writeVinf (vinf, {{0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.noTracker = true;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.count () == 1);
    CHECK (vols.skipped ().empty ());

    /* Add broken vol 1 to vinf -> appears in skipped_. */
    writeVinf (vinf, {{0, v0}, {1, v1}});
    bool permChg = false;
    (void) vols.rescanLiveVolumes (opts.volFilter, true, permChg);
    CHECK (vols.count () == 1);
    CHECK (hasSkip (vols, 1));

    /* Remove broken vol 1 from vinf -> pruned from skipped_. */
    writeVinf (vinf, {{0, v0}});
    (void) vols.rescanLiveVolumes (opts.volFilter, true, permChg);
    CHECK (!hasSkip (vols, 1));

    /* Add broken vol 2 to vinf -> appears in skipped_. */
    writeVinf (vinf, {{0, v0}, {2, v2}});
    (void) vols.rescanLiveVolumes (opts.volFilter, true, permChg);
    CHECK (hasSkip (vols, 2));

    /* Create valid vol 2 -> opened and pruned from skipped_. */
    writeChainedVol (v2, 2, -1, "");
    CHECK (vols.rescanLiveVolumes (opts.volFilter, true, permChg));
    CHECK (vols.count () == 2);
    CHECK (!hasSkip (vols, 2));
    std::printf ("PASS case (b): vinf rescan adds broken, prunes removed, and opens recovered volumes\n");
  }
} // namespace

int main ()
{
  char tmpl[] = "/tmp/repro-p17.XXXXXX";
  char *d = ::mkdtemp (tmpl);
  CHECK (d != nullptr);
  const std::string dir (d);
  caseNoVinfPartialRecovery (dir);
  caseVinfRescanSync (dir);
  const std::string rm = "rm -rf " + dir;
  (void) std::system (rm.c_str ());
  std::printf ("ALL REPRO_P1_7 CHECKS PASSED\n");
  return 0;
}
