/*
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#include "storage/VolumeLayout.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace cub_volmap
{
  namespace
  {
    /* Single source of truth for supported CUBRID on-disk volume versions (ordered ascending).
     * Spec selection, out-of-range fallback, warning banners, and --version range all read from here. */
    constexpr VersionSpec kSupportedVersions[] = {
      {10, 1, "10.1", VolumeLayout::V101},
      {10, 2, "10.2", VolumeLayout::Pre114},
      {11, 0, "11.0", VolumeLayout::Pre114},
      {11, 1, "11.1", VolumeLayout::Pre114},
      {11, 2, "11.2", VolumeLayout::Pre114},
      {11, 3, "11.3", VolumeLayout::Pre114},
      {11, 4, "11.4", VolumeLayout::V114Plus},
      {11, 5, "11.5", VolumeLayout::V114Plus},
    };
    constexpr size_t kNumSupportedVersions = sizeof (kSupportedVersions) / sizeof (kSupportedVersions[0]);

    int64_t verKey (int64_t maj, int64_t min) noexcept
    {
      return maj * 100 + min;
    }

    bool parseReleaseMajorMinor (const std::string &rel, int64_t &majOut, int64_t &minOut) noexcept
    {
      const size_t n = rel.size ();
      if (n < 3)
	{
	  return false;
	}
      size_t p = 0;
      auto isDig = [] (char c) noexcept { return c >= '0' && c <= '9'; };
      if (!isDig (rel[p]))
	{
	  return false;
	}
      int64_t maj = 0;
      while (p < n && isDig (rel[p]))
	{
	  maj = maj * 10 + (rel[p] - '0');
	  if (maj > 99)
	    {
	      return false;
	    }
	  p++;
	}
      if (p >= n || rel[p] != '.')
	{
	  return false;
	}
      p++;
      if (p >= n || !isDig (rel[p]))
	{
	  return false;
	}
      int64_t min = 0;
      while (p < n && isDig (rel[p]))
	{
	  min = min * 10 + (rel[p] - '0');
	  if (min > 99)
	    {
	      return false;
	    }
	  p++;
	}
      if (maj < 8 || maj > 99 || min < 0 || min > 99)
	{
	  return false;
	}
      while (p < n)
	{
	  if (rel[p] != '.')
	    {
	      return false;
	    }
	  p++;
	  if (p >= n || !isDig (rel[p]))
	    {
	      return false;
	    }
	  while (p < n && isDig (rel[p]))
	    {
	      p++;
	    }
	}
      majOut = maj;
      minOut = min;
      return true;
    }

    bool readExactPage0 (int fd, std::vector<char> &bufOut)
    {
      char hdr4k[4096];
      if (pread (fd, hdr4k, sizeof (hdr4k), 0) != static_cast<ssize_t> (sizeof (hdr4k)))
	{
	  return false;
	}
      const size_t minNeeded = static_cast<size_t> (userAreaOffset ()) + sizeof (DISK_VOLUME_HEADER);
      if (minNeeded > sizeof (hdr4k))
	{
	  return false;
	}
      const auto *vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (hdr4k + userAreaOffset ());
      if (std::strncmp (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME)) != 0)
	{
	  return false;
	}
      const int pgSz = static_cast<int> (vhdr->iopagesize);
      if (pgSz < 4096 || pgSz > 65536 || (pgSz & (pgSz - 1)) != 0)
	{
	  return false;
	}
      bufOut.resize (static_cast<size_t> (pgSz));
      std::memcpy (bufOut.data (), hdr4k, sizeof (hdr4k));
      if (pgSz > static_cast<int> (sizeof (hdr4k)))
	{
	  const size_t rem = static_cast<size_t> (pgSz) - sizeof (hdr4k);
	  if (pread (fd, bufOut.data () + sizeof (hdr4k), rem, static_cast<off_t> (sizeof (hdr4k)))
	      != static_cast<ssize_t> (rem))
	    {
	      return false;
	    }
	}
      return true;
    }
  } // namespace

  const VersionSpec &VolumeLayoutDetector::minSupported () noexcept
  {
    return kSupportedVersions[0];
  }

  const VersionSpec &VolumeLayoutDetector::maxSupported () noexcept
  {
    return kSupportedVersions[kNumSupportedVersions - 1];
  }

  std::string VolumeLayoutDetector::supportedRangeString ()
  {
    return std::string (minSupported ().label) + "-" + maxSupported ().label;
  }

  VersionMatch VolumeLayoutDetector::resolveVersion (const std::string &rel)
  {
    VersionMatch out;
    int64_t maj = 0, min = 0;
    if (!parseReleaseMajorMinor (rel, maj, min))
      {
	return out;
      }
    out.detectedVersion = rel;
    const int64_t k = verKey (maj, min);
    const VersionSpec &lo = minSupported ();
    const VersionSpec &hi = maxSupported ();
    if (k < verKey (lo.major, lo.minor))
      {
	out.relation = VersionRelation::BelowMin;
	out.supported = false;
	out.appliedSpec = lo.label;
	out.appliedLayout = lo.layout;
	return out;
      }
    if (k > verKey (hi.major, hi.minor))
      {
	out.relation = VersionRelation::AboveMax;
	out.supported = false;
	out.appliedSpec = hi.label;
	out.appliedLayout = hi.layout;
	return out;
      }
    const VersionSpec *floorSpec = &lo;
    for (size_t i = 0; i < kNumSupportedVersions; i++)
      {
	const int64_t ek = verKey (kSupportedVersions[i].major, kSupportedVersions[i].minor);
	if (ek == k)
	  {
	    out.relation = VersionRelation::Exact;
	    out.supported = true;
	    out.appliedSpec = kSupportedVersions[i].label;
	    out.appliedLayout = kSupportedVersions[i].layout;
	    return out;
	  }
	if (ek < k)
	  {
	    floorSpec = &kSupportedVersions[i];
	  }
      }
    out.relation = VersionRelation::BetweenKnown;
    out.supported = false;
    out.appliedSpec = floorSpec->label;
    out.appliedLayout = floorSpec->layout;
    return out;
  }

  VersionMatch VolumeLayoutDetector::makeBelowMinMatch (const std::string &detectedLabel)
  {
    VersionMatch out;
    const VersionSpec &lo = minSupported ();
    out.relation = VersionRelation::BelowMin;
    out.supported = false;
    out.detectedVersion = detectedLabel;
    out.appliedSpec = lo.label;
    out.appliedLayout = lo.layout;
    return out;
  }

  std::string VolumeLayoutDetector::unsupportedBanner (const std::string &detected, const std::string &appliedSpec)
  {
    return "unsupported volume version " + (detected.empty () ? std::string ("unknown") : detected) + " - shown using "
	   + (appliedSpec.empty () ? std::string ("?") : appliedSpec) + " layout, values may be wrong";
  }

  const char *VolumeLayoutDetector::layoutName (VolumeLayout layout) noexcept
  {
    switch (layout)
      {
      case VolumeLayout::V101:
	return "10.1";
      case VolumeLayout::Pre114:
	return "10.2-11.3";
      case VolumeLayout::V114Plus:
	return "11.4+";
      default:
	return "unknown";
      }
  }

  int VolumeLayoutDetector::userAreaSize (VolumeLayout layout, int iopagesize) noexcept
  {
    int n = iopagesize - userAreaOffset ();
    if (layout != VolumeLayout::V101)
      {
	n -= static_cast<int> (sizeof (FILEIO_PAGE_WATERMARK));
      }
    return n;
  }

  int VolumeLayoutDetector::probeVolCreation (const char *page0) noexcept
  {
    const char *base = page0 + userAreaOffset ();
    const auto *vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (base);
    const INT32 rawType = readRawVolType (base);
    if (vhdr->sect_npgs != kSectNPages || rawType < static_cast<INT32> (DB_PERMANENT_VOLTYPE)
	|| rawType > static_cast<INT32> (DB_TEMPORARY_VOLTYPE))
      {
	return -1;
      }
    int found = -1;
    for (int shift = 0; shift >= -8; shift -= 8)
      {
	INT16 nv = 0, fName = 0, fNext = 0, fRem = 0;
	std::memcpy (&nv, base + offsetof (DISK_VOLUME_HEADER, next_volid) + shift, sizeof (nv));
	std::memcpy (&fName, base + offsetof (DISK_VOLUME_HEADER, offset_to_vol_fullname) + shift, sizeof (fName));
	std::memcpy (&fNext, base + offsetof (DISK_VOLUME_HEADER, offset_to_next_vol_fullname) + shift, sizeof (fNext));
	std::memcpy (&fRem, base + offsetof (DISK_VOLUME_HEADER, offset_to_vol_remarks) + shift, sizeof (fRem));

	if (fName != 0 || fNext <= 0 || fRem < fNext || nv < -1 || nv > kMaxVolId)
	  {
	    continue;
	  }
	if (found != -1)
	  {
	    return -1; // ambiguous
	  }
	found = (shift == 0) ? 1 : 0;
      }
    return found;
  }

  int VolumeLayoutDetector::probeWatermark (const std::string &path, int fd, int iopagesize)
  {
    struct stat st;
    if (fstat (fd, &st) != 0 || st.st_size < static_cast<off_t> (iopagesize) * 2)
      {
	return -1;
      }
    std::vector<char> pg (static_cast<size_t> (iopagesize));
    int hit = 0;
    int seen = 0;
    const off_t rawPages = st.st_size / iopagesize;
    const PAGEID npages = (rawPages > INT32_MAX) ? INT32_MAX : static_cast<PAGEID> (rawPages);
    for (PAGEID p = 1; p < npages && seen < kWatermarkSamples; p++)
      {
	if (pread (fd, pg.data (), static_cast<size_t> (iopagesize), static_cast<off_t> (p) * iopagesize) != iopagesize)
	  {
	    break;
	  }
	if (std::memcmp (pg.data (), "\0\0\0\0\0\0\0\0", 8) == 0)
	  {
	    continue;
	  }
	seen++;
	hit += (std::memcmp (pg.data (), pg.data () + iopagesize - 8, 8) == 0) ? 1 : 0;
      }
    if (seen < kWatermarkMinSamples)
      {
	return -1;
      }
    if (hit >= seen * 3 / 4)
      {
	if (hit < seen)
	  {
	    std::fprintf (stderr,
			  "volmap: %s: %d of %d sampled pages do not end with their watermark (torn or being written)\n",
			  path.c_str (), seen - hit, seen);
	  }
	return 1;
      }
    if (hit <= 1)
      {
	return 0;
      }
    std::fprintf (stderr, "volmap: %s: watermark found on %d of %d sampled pages - layout undecided\n",
		  path.c_str (), hit, seen);
    return -1;
  }

  bool VolumeLayoutDetector::parseChainHeader (const char *page0, size_t len, VolumeChainHeader &out)
  {
    out = VolumeChainHeader{};
    const size_t minNeeded = static_cast<size_t> (userAreaOffset ()) + sizeof (DISK_VOLUME_HEADER);
    if (page0 == nullptr || len < 4096 || len < minNeeded)
      {
	return false;
      }
    const char *base = page0 + userAreaOffset ();
    const auto *vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (base);
    if (std::strncmp (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME)) != 0)
      {
	return false;
      }
    const int pgSz = static_cast<int> (vhdr->iopagesize);
    const bool badPg = (pgSz < 4096 || pgSz > 65536 || (pgSz & (pgSz - 1)) != 0);
    const INT32 rawType = readRawVolType (base);
    const bool badType = (rawType < static_cast<INT32> (DB_PERMANENT_VOLTYPE)
			  || rawType > static_cast<INT32> (DB_TEMPORARY_VOLTYPE));
    if (badPg || badType || vhdr->sect_npgs != kSectNPages || vhdr->volid < 0 || vhdr->volid > kMaxVolId)
      {
	return false;
      }

    out.valid = true;
    out.volid = vhdr->volid;

    const int vc = probeVolCreation (page0);
    if (vc < 0)
      {
	out.shiftKnown = false;
	return true;
      }
    out.shiftKnown = true;
    out.shift = (vc == 1) ? 0 : -8;

    INT16 nv = -1, fName = -1, fNext = -1, fRem = -1;
    std::memcpy (&nv, base + offsetof (DISK_VOLUME_HEADER, next_volid) + out.shift, sizeof (nv));
    std::memcpy (&fName, base + offsetof (DISK_VOLUME_HEADER, offset_to_vol_fullname) + out.shift, sizeof (fName));
    std::memcpy (&fNext, base + offsetof (DISK_VOLUME_HEADER, offset_to_next_vol_fullname) + out.shift, sizeof (fNext));
    std::memcpy (&fRem, base + offsetof (DISK_VOLUME_HEADER, offset_to_vol_remarks) + out.shift, sizeof (fRem));
    out.nextVolId = nv;

    const size_t vfBase = static_cast<size_t> (userAreaOffset ()) + offsetof (DISK_VOLUME_HEADER, var_fields)
			  + static_cast<size_t> (out.shift);
    const size_t bound = std::min (len, static_cast<size_t> (pgSz));
    auto extractStr = [&] (INT16 off) -> std::string {
      if (off < 0)
	{
	  return {};
	}
      const size_t pos = vfBase + static_cast<size_t> (off);
      if (pos >= bound)
	{
	  return {};
	}
      const void *nul = std::memchr (page0 + pos, '\0', bound - pos);
      const size_t slen = (nul != nullptr) ? static_cast<size_t> (static_cast<const char *> (nul) - (page0 + pos))
					   : (bound - pos);
      return std::string (page0 + pos, slen);
    };
    out.volFullname = extractStr (fName);
    if (nv >= 0 && fNext > 0 && fRem >= fNext)
      {
	out.nextVolFullname = extractStr (fNext);
      }
    return true;
  }

  bool VolumeLayoutDetector::readChainHeaderFromFile (const std::string &path, VolumeChainHeader &out)
  {
    out = VolumeChainHeader{};
    const int fd = open (path.c_str (), O_RDONLY);
    if (fd < 0)
      {
	return false;
      }
    std::vector<char> page0;
    const bool ok = readExactPage0 (fd, page0);
    close (fd);
    if (!ok)
      {
	return false;
      }
    return parseChainHeader (page0.data (), page0.size (), out);
  }

  VolumeLayout VolumeLayoutDetector::probeVolume (const std::string &path)
  {
    const int fd = open (path.c_str (), O_RDONLY);
    if (fd < 0)
      {
	return VolumeLayout::Unknown;
      }
    std::vector<char> page0;
    VolumeLayout lay = VolumeLayout::Unknown;
    if (readExactPage0 (fd, page0))
      {
	const auto *vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (page0.data () + userAreaOffset ());
	const int vc = probeVolCreation (page0.data ());
	if (vc == 1)
	  {
	    lay = VolumeLayout::V114Plus;
	  }
	else if (vc == 0)
	  {
	    const int wm = probeWatermark (path, fd, vhdr->iopagesize);
	    lay = (wm == 0) ? VolumeLayout::V101 : (wm == 1) ? VolumeLayout::Pre114 : VolumeLayout::Unknown;
	  }
      }
    close (fd);
    return lay;
  }
} // namespace cub_volmap
