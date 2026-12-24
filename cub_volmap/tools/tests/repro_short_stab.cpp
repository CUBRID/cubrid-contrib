#include "ondisk/CubridHeaders.hpp"
#include "storage/FdCache.hpp"
#include "storage/Volume.hpp"
#include "storage/VolumeLayout.hpp"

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
	  std::fprintf (stderr, "REPRO_SHORT_STAB CHECK FAILED at line %d: %s\n", __LINE__, #cond);      \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 4096;
  constexpr DKNSECTS kNSects = 33000; // > 4064 * 8 (32512) and > 4056 * 8 (32448)

  void writeSparseVol (const std::string &path, DKNSECTS nsect, DKNPAGES stabNPages, bool setLastBit)
  {
    const int prv = userAreaOffset ();
    const int userSz = VolumeLayoutDetector::userAreaSize (VolumeLayout::V114Plus, kPgSz);
    std::vector<char> page (kPgSz, 0);

    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    REPRO_CHECK (fd >= 0);
    const off_t totalBytes = static_cast<off_t> (nsect) * kSectNPages * kPgSz;
    REPRO_CHECK (::ftruncate (fd, totalBytes) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = kPgSz;
    vhdr->volid = 0;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = nsect;
    vhdr->stab_npages = stabNPages;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = stabNPages;
    vhdr->boot_hfid = {{-1, -1}, -1};
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = 0;
    pr1->ptype = PAGE_VOLBITMAP;
    page[prv] = 0x03; // sects 0..1 reserved
    REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);

    if (stabNPages >= 2)
      {
	std::memset (page.data (), 0, kPgSz);
	auto *pr2 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
	pr2->pageid = 2;
	pr2->volid = 0;
	pr2->ptype = PAGE_VOLBITMAP;
	if (setLastBit)
	  {
	    const size_t bitsPerPage = static_cast<size_t> (userSz) * CHAR_BIT;
	    const size_t rem = static_cast<size_t> (nsect - 1) - bitsPerPage;
	    const size_t byteIdx = static_cast<size_t> (prv) + rem / CHAR_BIT;
	    const int bit = static_cast<int> (rem % CHAR_BIT);
	    page[byteIdx] = static_cast<char> (1U << bit);
	  }
	REPRO_CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (2) * kPgSz) == kPgSz);
      }
    ::close (fd);
  }
} // namespace

int main ()
{
  const std::string dir = "/tmp/volmap_repro_short_stab_" + std::to_string (getpid ());
  (void) std::system (("rm -rf " + dir).c_str ());
  REPRO_CHECK (mkdir (dir.c_str (), 0755) == 0);

  const std::string shortVol = dir + "/short_vol";
  const std::string okVol = dir + "/ok_vol";
  writeSparseVol (shortVol, kNSects, 1, false);
  writeSparseVol (okVol, kNSects, 2, true);

  FdCache cache;
  const VersionMatch vm115 = VolumeLayoutDetector::resolveVersion ("11.5.0");
  REPRO_CHECK (vm115.supported);

  /* 1. Supported volume with undersized stab_npages must fail as Damaged. */
  {
    Volume vol (shortVol, cache);
    OpenError err;
    REPRO_CHECK (!vol.openAndParse (VolumeLayout::V114Plus, vm115, 0, err));
    REPRO_CHECK (err.cause == SkipCause::Damaged);
  }

  /* 2. Supported volume with sufficient stab_npages=2 reads the tail bit cleanly. */
  {
    Volume vol (okVol, cache);
    OpenError err;
    REPRO_CHECK (vol.openAndParse (VolumeLayout::V114Plus, vm115, 0, err));
    REPRO_CHECK (vol.read ().stab[0] == 1);
    REPRO_CHECK (vol.read ().stab[kNSects - 1] == 1);
  }

  /* 3. Out-of-range volume with undersized stab_npages marks stabOutOfRange() instead of trusting it. */
  {
    const VersionMatch vm93 = VolumeLayoutDetector::resolveVersion ("9.3.9");
    REPRO_CHECK (!vm93.supported);
    Volume vol (shortVol, cache);
    OpenError err;
    REPRO_CHECK (vol.openAndParse (VolumeLayout::V101, vm93, 0, err));
    REPRO_CHECK (vol.isUnsupportedVersion ());
    REPRO_CHECK (vol.stabOutOfRange ());
  }

  /* 4. Live refresh rejects a grown header whose stab_npages cannot cover nsect_total,
   *    and keeps prior read_.stab intact. */
  {
    Volume vol (okVol, cache);
    OpenError err;
    REPRO_CHECK (vol.openAndParse (VolumeLayout::V114Plus, vm115, 0, err));
    REPRO_CHECK (vol.read ().stab[kNSects - 1] == 1);

    /* Rewrite page 0 with nsect_total=40000 and stab_npages=1 (keep physical size large enough). */
    const int fd = ::open (okVol.c_str (), O_RDWR);
    REPRO_CHECK (fd >= 0);
    REPRO_CHECK (::ftruncate (fd, static_cast<off_t> (40000) * kSectNPages * kPgSz) == 0);
    std::vector<char> page0 (kPgSz, 0);
    REPRO_CHECK (::pread (fd, page0.data (), kPgSz, 0) == kPgSz);
    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page0.data () + userAreaOffset ());
    vhdr->nsect_total = 40000;
    vhdr->stab_npages = 1;
    REPRO_CHECK (::pwrite (fd, page0.data (), kPgSz, 0) == kPgSz);
    ::close (fd);

    bool oom = false;
    REPRO_CHECK (!vol.refreshHeaderForWrite (&oom));
    REPRO_CHECK (!oom);
    REPRO_CHECK (vol.writeNSectTotal () == kNSects);
    REPRO_CHECK (vol.read ().stab[kNSects - 1] == 1);
  }

  (void) std::system (("rm -rf " + dir).c_str ());
  std::printf ("  ok   repro_short_stab: undersized stab_npages rejected in openAndParse/refresh/OOR\n");
  return 0;
}
