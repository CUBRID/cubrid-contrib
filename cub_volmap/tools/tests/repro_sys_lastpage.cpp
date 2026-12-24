#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FdCache.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/Volume.hpp"
#include "storage/VolumeLayout.hpp"
#include "storage/VolumeRepository.hpp"

#include <climits>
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
	  std::fprintf (stderr, "REPRO_SYS_LASTPAGE CHECK FAILED at line %d: %s\n", __LINE__, #cond);    \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;
  constexpr DKNSECTS kNSects = 2;

  void writeVolWithSysLast (const std::string &path, PAGEID sysLast)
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
    vhdr->volid = 0;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = kNSects;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = sysLast;
    vhdr->boot_hfid = {{-1, -1}, -1};
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = 0;
    pr1->ptype = PAGE_VOLBITMAP;
    page[prv] = 0x03;
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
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
} // namespace

int main ()
{
  const std::string dir = "/tmp/volmap_repro_sys_lastpage_" + std::to_string (getpid ());
  (void) std::system (("rm -rf " + dir).c_str ());
  REPRO_CHECK (mkdir (dir.c_str (), 0755) == 0);

  FdCache cache;
  const VersionMatch vm115 = VolumeLayoutDetector::resolveVersion ("11.5.0");
  const VersionMatch vm120 = VolumeLayoutDetector::resolveVersion ("12.0.0");
  REPRO_CHECK (vm115.supported && !vm120.supported);

  const PAGEID totalPages = kNSects * kSectNPages;
  const PAGEID badValues[] = { INT32_MAX, totalPages - 1, -1, 0 };
  for (PAGEID bad : badValues)
    {
      const std::string p = dir + "/bad_" + std::to_string (bad);
      writeVolWithSysLast (p, bad);
      Volume vol (p, cache);
      OpenError err;
      REPRO_CHECK (!vol.openAndParse (VolumeLayout::V114Plus, vm115, 0, err));
      REPRO_CHECK (err.cause == SkipCause::Damaged);
      REPRO_CHECK (err.message.find ("invalid sys_lastpage") != std::string::npos);
    }

  /* Valid sys_lastpage == stabEnd (1) succeeds. */
  const std::string goodPath = dir + "/good";
  writeVolWithSysLast (goodPath, 1);
  {
    Volume vol (goodPath, cache);
    OpenError err;
    REPRO_CHECK (vol.openAndParse (VolumeLayout::V114Plus, vm115, 0, err));
    REPRO_CHECK (vol.sysLastPage () == 1);
  }

  /* Full VolumeRepository + DiagnosticsEngine path with vinf listing a corrupt sys_lastpage=INT32_MAX
   * volume reports volume_header_damaged and triggers --check exit 2. */
  const std::string v0 = dir + "/db";
  const std::string v1 = dir + "/db_x001";
  const std::string vinf = dir + "/db_vinf";
  writeVolWithSysLast (v0, 1);
  writeVolWithSysLast (v1, INT32_MAX);
  writeLgat115 (dir + "/db_lgat");
  {
    FILE *fp = std::fopen (vinf.c_str (), "w");
    REPRO_CHECK (fp != nullptr);
    std::fprintf (fp, "0 %s\n1 %s\n", v0.c_str (), v1.c_str ());
    std::fclose (fp);
  }
  {
    Options opts;
    opts.dbArg = vinf;
    opts.check = true;
    VolumeRepository vols;
    REPRO_CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    BufferPoolSnapshot bufmap;
    RecordInspector inspector (vols, files);
    const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, vols, files, bufmap, inspector, 0, 0, -1, -1);
    REPRO_CHECK (rep.shouldExit2 (opts));
    bool foundDamaged = false;
    for (const auto &f : rep.findings)
      {
	if (f.kind == "volume_header_damaged")
	  {
	    foundDamaged = true;
	  }
      }
    REPRO_CHECK (foundDamaged);
  }

  /* Out-of-range AboveMax volume (12.0.0) with stabTrusted and sys_lastpage=INT32_MAX clamps to stabEnd (1). */
  {
    Volume vol (v1, cache);
    OpenError err;
    REPRO_CHECK (vol.openAndParse (VolumeLayout::V114Plus, vm120, 1, err));
    REPRO_CHECK (vol.isUnsupportedVersion ());
    REPRO_CHECK (!vol.stabOutOfRange ());
    REPRO_CHECK (vol.sysLastPage () == 1);
  }

  (void) std::system (("rm -rf " + dir).c_str ());
  std::printf ("  ok   repro_sys_lastpage: invalid sys_lastpage rejected on supported and clamped on OOR\n");
  return 0;
}
