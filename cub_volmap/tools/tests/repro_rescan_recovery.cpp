#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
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

#define REPRO_CHECK(cond)                                                                                    \
  do                                                                                                         \
    {                                                                                                        \
      if (!(cond))                                                                                           \
	{                                                                                                    \
	  std::fprintf (stderr, "REPRO_RESCAN_RECOVERY CHECK FAILED at line %d: %s\n", __LINE__, #cond);     \
	  std::abort ();                                                                                     \
	}                                                                                                    \
    }                                                                                                        \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;
  constexpr DKNSECTS kNSects = 2;

  void writeVol (const std::string &path, INT16 volid, INT16 nextVolId, const std::string &nextPath)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    REPRO_CHECK (fd >= 0);
    REPRO_CHECK (::ftruncate (fd, static_cast<off_t> (kNSects) * kSectNPages * kPgSz) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = kPgSz;
    vhdr->volid = volid;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = kNSects;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{-1, -1}, -1};
    vhdr->next_volid = nextVolId;

    INT16 off = 0;
    const size_t vfAbs = static_cast<size_t> (prv) + offsetof (DISK_VOLUME_HEADER, var_fields);
    vhdr->offset_to_vol_fullname = off;
    std::memcpy (page.data () + vfAbs + static_cast<size_t> (off), path.c_str (), path.size () + 1);
    off = static_cast<INT16> (off + static_cast<int> (path.size () + 1));
    if (!nextPath.empty ())
      {
	vhdr->offset_to_next_vol_fullname = off;
	std::memcpy (page.data () + vfAbs + static_cast<size_t> (off), nextPath.c_str (), nextPath.size () + 1);
	off = static_cast<INT16> (off + static_cast<int> (nextPath.size () + 1));
      }
    else
      {
	vhdr->offset_to_next_vol_fullname = off;
	page[vfAbs + static_cast<size_t> (off)] = '\0';
	off = static_cast<INT16> (off + 1);
      }
    vhdr->offset_to_vol_remarks = off;
    page[vfAbs + static_cast<size_t> (off)] = '\0';
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = volid;
    pr1->ptype = PAGE_VOLBITMAP;
    page[prv] = 0x01;
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);

    /* Write matching page watermarks on pages 1..5 so probeVolCreation() detects V114Plus (shift=0). */
    std::memset (page.data (), 0, kPgSz);
    for (int p = 2; p <= 5; p++)
      {
	uint64_t wm = static_cast<uint64_t> (p) + 100ULL;
	std::memcpy (page.data (), &wm, sizeof (wm));
	std::memcpy (page.data () + kPgSz - sizeof (wm), &wm, sizeof (wm));
	REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (p) * kPgSz) == kPgSz);
      }
    ::close (fd);
  }

  void writeLgat115 (const std::string &path)
  {
    std::vector<unsigned char> lgat (512, 0);
    std::memcpy (lgat.data () + 16, "CUBRID/LogActive", 16);
    std::memcpy (lgat.data () + 64, "11.5.0", 7);
    const INT16 iop = kPgSz, logp = kPgSz;
    std::memcpy (lgat.data () + 64 + 20, &iop, sizeof (iop));
    std::memcpy (lgat.data () + 64 + 22, &logp, sizeof (logp));
    lgat[64 + 24] = 1;
    FILE *fp = std::fopen (path.c_str (), "wb");
    REPRO_CHECK (fp != nullptr);
    REPRO_CHECK (std::fwrite (lgat.data (), 1, lgat.size (), fp) == lgat.size ());
    std::fclose (fp);
  }

  void writeCorruptFile (const std::string &path)
  {
    FILE *fp = std::fopen (path.c_str (), "wb");
    REPRO_CHECK (fp != nullptr);
    std::vector<char> junk (kPgSz, 0x5A);
    REPRO_CHECK (std::fwrite (junk.data (), 1, junk.size (), fp) == junk.size ());
    std::fclose (fp);
  }

  void runCaseVinfRecovery (const std::string &dir)
  {
    const std::string sub = dir + "/vinf";
    REPRO_CHECK (mkdir (sub.c_str (), 0755) == 0);
    const std::string v0 = sub + "/db";
    const std::string v1 = sub + "/db_x001";
    const std::string vinf = sub + "/db_vinf";

    writeVol (v0, 0, -1, "");
    writeCorruptFile (v1);
    writeLgat115 (sub + "/db_lgat");
    {
      FILE *fp = std::fopen (vinf.c_str (), "w");
      REPRO_CHECK (fp != nullptr);
      std::fprintf (fp, "0 %s\n1 %s\n", v0.c_str (), v1.c_str ());
      std::fclose (fp);
    }

    Options opts;
    opts.dbArg = vinf;
    opts.check = true;
    VolumeRepository vols;
    REPRO_CHECK (vols.resolveAndOpen (opts));
    REPRO_CHECK (vols.count () == 1);
    REPRO_CHECK (vols.skippedSelectedCount (opts.volFilter) == 1);

    FileRegistry files;
    BufferPoolSnapshot bufmap;
    RecordInspector inspector (vols, files);
    const DiagnosticReport before = DiagnosticsEngine::evaluate (opts, vols, files, bufmap, inspector, 0, 0, -1, -1);
    REPRO_CHECK (!before.findings.empty ());

    /* Recover vol 1 and rescan. */
    writeVol (v1, 1, -1, "");
    bool inodeChanged = false;
    REPRO_CHECK (vols.rescanLiveVolumes (opts.volFilter, true, inodeChanged));
    REPRO_CHECK (vols.count () == 2);
    REPRO_CHECK (vols.skipped ().empty ());
    REPRO_CHECK (vols.skippedSelectedCount (opts.volFilter) == 0);

    const DiagnosticReport after = DiagnosticsEngine::evaluate (opts, vols, files, bufmap, inspector, 0, 0, -1, -1);
    REPRO_CHECK (after.findings.empty ());
  }

  void runCaseChainRecovery (const std::string &dir)
  {
    const std::string sub = dir + "/chain";
    REPRO_CHECK (mkdir (sub.c_str (), 0755) == 0);
    const std::string v0 = sub + "/db";
    const std::string v1 = sub + "/db_x001";

    writeVol (v0, 0, 1, v1);
    writeLgat115 (sub + "/db_lgat");

    Options opts;
    opts.dbArg = v0;
    VolumeRepository vols;
    REPRO_CHECK (vols.resolveAndOpen (opts));
    REPRO_CHECK (vols.count () == 1);
    REPRO_CHECK (vols.skippedSelectedCount (opts.volFilter) == 1);

    /* Place valid vol 1 at chained target path and rescan. */
    writeVol (v1, 1, -1, "");
    bool inodeChanged = false;
    REPRO_CHECK (vols.rescanLiveVolumes (opts.volFilter, true, inodeChanged));
    REPRO_CHECK (vols.count () == 2);
    REPRO_CHECK (vols.skipped ().empty ());
    REPRO_CHECK (vols.skippedSelectedCount (opts.volFilter) == 0);
  }
} // namespace

int main ()
{
  const std::string dir = "/tmp/volmap_repro_rescan_rec_" + std::to_string (getpid ());
  (void) std::system (("rm -rf " + dir).c_str ());
  REPRO_CHECK (mkdir (dir.c_str (), 0755) == 0);

  runCaseVinfRecovery (dir);
  runCaseChainRecovery (dir);

  (void) std::system (("rm -rf " + dir).c_str ());
  std::printf ("  ok   repro_rescan_recovery: stale skipped_ cleared after vinf and chain recovery\n");
  return 0;
}
