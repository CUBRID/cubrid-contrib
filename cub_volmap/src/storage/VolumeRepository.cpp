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

#include "storage/VolumeRepository.hpp"
#include "core/FormatUtil.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <libgen.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    std::string canonicalPath (const std::string &p)
    {
      char buf[PATH_MAX];
      if (realpath (p.c_str (), buf) != nullptr)
	{
	  return buf;
	}
      return p;
    }

    std::string dirOfPath (const std::string &p)
    {
      const size_t slash = p.rfind ('/');
      if (slash == std::string::npos)
	{
	  return ".";
	}
      if (slash == 0)
	{
	  return "/";
	}
      return p.substr (0, slash);
    }

    bool stripTrailingVolExt (std::string &s)
    {
      const size_t n = s.size ();
      if (n < 3)
	{
	  return false;
	}
      size_t i = n;
      while (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9')
	{
	  i--;
	}
      if (i == n || i < 2 || s[i - 1] != 'x' || s[i - 2] != '_')
	{
	  return false;
	}
      s.erase (i - 2);
      return !s.empty ();
    }

    bool sameInodeOrPath (const std::string &a, const std::string &b)
    {
      if (canonicalPath (a) == canonicalPath (b))
	{
	  return true;
	}
      struct stat sa{}, sb{};
      return (stat (a.c_str (), &sa) == 0 && stat (b.c_str (), &sb) == 0
	      && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino);
    }

    bool isVolumeRelocated (const std::string &actualPath, const std::string &headerFullname)
    {
      if (headerFullname.empty ())
	{
	  return false;
	}
      const std::string hdrDir = dirOfPath (headerFullname);
      const std::string actDir = dirOfPath (actualPath);
      return !FormatUtil::sameDir (hdrDir.c_str (), actDir.c_str ());
    }

    bool resolveChainTarget (const std::string &storedPath, const std::string &baseDir, bool relocated,
			     std::string &resolvedOut, bool &usedFallbackOut)
    {
      usedFallbackOut = false;
      struct stat st{};
      if (!relocated && !storedPath.empty () && stat (storedPath.c_str (), &st) == 0 && S_ISREG (st.st_mode))
	{
	  resolvedOut = storedPath;
	  return true;
	}
      const char *base = FormatUtil::basenameOf (storedPath.c_str ());
      if (base != nullptr && base[0] != '\0')
	{
	  const std::string fb = (baseDir == "/") ? ("/" + std::string (base)) : (baseDir + "/" + base);
	  if (stat (fb.c_str (), &st) == 0 && S_ISREG (st.st_mode))
	    {
	      resolvedOut = fb;
	      usedFallbackOut = true;
	      return true;
	    }
	}
      resolvedOut = storedPath;
      return false;
    }

    constexpr int kMaxChainHops = kMaxVolId + 1;

    bool dryWalkReachesTarget (const std::string &startPath, const VolumeChainHeader &startHdr,
			       const std::string &baseDir, const std::string &targetPath)
    {
      if (sameInodeOrPath (startPath, targetPath))
	{
	  return true;
	}
      const bool relocated = isVolumeRelocated (startPath, startHdr.volFullname);
      VolumeChainHeader cur = startHdr;
      std::vector<INT16> seen;
      if (cur.valid)
	{
	  seen.push_back (cur.volid);
	}
      for (int hop = 0; hop < kMaxChainHops && cur.valid && cur.nextVolId >= 0 && !cur.nextVolFullname.empty (); hop++)
	{
	  if (std::find (seen.begin (), seen.end (), cur.nextVolId) != seen.end ())
	    {
	      break;
	    }
	  seen.push_back (cur.nextVolId);
	  std::string nextPath;
	  bool fb = false;
	  if (!resolveChainTarget (cur.nextVolFullname, baseDir, relocated, nextPath, fb))
	    {
	      break;
	    }
	  if (sameInodeOrPath (nextPath, targetPath))
	    {
	      return true;
	    }
	  VolumeChainHeader nextHdr;
	  if (!VolumeLayoutDetector::readChainHeaderFromFile (nextPath, nextHdr) || !nextHdr.valid
	      || nextHdr.volid != cur.nextVolId)
	    {
	      break;
	    }
	  cur = std::move (nextHdr);
	}
      return false;
    }
  } // namespace

  const char *SkippedVolume::causeName () const noexcept
  {
    switch (cause)
      {
      case SkipCause::Unreadable:
	return "unreadable";
      case SkipCause::Damaged:
	return "damaged";
      case SkipCause::Unrecognized:
	return "unrecognized";
      case SkipCause::Unsupported:
	return "unsupported_release";
      }
    return "unreadable";
  }

  bool VolumeRepository::hasUnsupportedVersion () const noexcept
  {
    if (versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported)
      {
	return true;
      }
    for (const auto &v : vols_)
      {
	if (v->isUnsupportedVersion ())
	  {
	    return true;
	  }
      }
    return false;
  }

  std::string VolumeRepository::unsupportedBanner () const
  {
    if (versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported)
      {
	return VolumeLayoutDetector::unsupportedBanner (versionMatch_.detectedVersion, versionMatch_.appliedSpec);
      }
    for (const auto &v : vols_)
      {
	if (v->isUnsupportedVersion ())
	  {
	    return VolumeLayoutDetector::unsupportedBanner (v->detectedVersion (), v->appliedSpec ());
	  }
      }
    return {};
  }

  void VolumeRepository::warnIfUnsupported () const
  {
    if (hasUnsupportedVersion ())
      {
	std::fprintf (stderr, "volmap: WARNING: %s\n", unsupportedBanner ().c_str ());
      }
  }

  bool VolumeRepository::hasUnsupportedSelected (const VolIdFilter &filter) const noexcept
  {
    if (!filter.isEnabled ())
      {
	return hasUnsupportedVersion ();
      }
    bool anySelectedOpened = false;
    for (const auto &v : vols_)
      {
	if (!filter.isSelected (v->volId ()))
	  {
	    continue;
	  }
	anySelectedOpened = true;
	if (v->isUnsupportedVersion ())
	  {
	    return true;
	  }
      }
    for (const auto &sk : skipped_)
      {
	if (filter.isSelected (sk.listedVolId) && sk.cause == SkipCause::Unsupported)
	  {
	    return true;
	  }
      }
    if (!anySelectedOpened && versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported)
      {
	return true;
      }
    return false;
  }

  bool VolumeRepository::unsupportedInfoSelected (const VolIdFilter &filter, std::string &detectedOut,
						  std::string &appliedSpecOut) const
  {
    if (!filter.isEnabled ())
      {
	if (versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported)
	  {
	    detectedOut = versionMatch_.detectedVersion;
	    appliedSpecOut = versionMatch_.appliedSpec;
	    return true;
	  }
	for (const auto &v : vols_)
	  {
	    if (v->isUnsupportedVersion ())
	      {
		detectedOut = v->detectedVersion ();
		appliedSpecOut = v->appliedSpec ();
		return true;
	      }
	  }
	return false;
      }

    bool anySelectedOpened = false;
    for (const auto &v : vols_)
      {
	if (!filter.isSelected (v->volId ()))
	  {
	    continue;
	  }
	anySelectedOpened = true;
	if (v->isUnsupportedVersion ())
	  {
	    detectedOut = v->detectedVersion ();
	    appliedSpecOut = v->appliedSpec ();
	    return true;
	  }
      }
    for (const auto &sk : skipped_)
      {
	if (filter.isSelected (sk.listedVolId) && sk.cause == SkipCause::Unsupported)
	  {
	    if (versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported)
	      {
		detectedOut = versionMatch_.detectedVersion;
		appliedSpecOut = versionMatch_.appliedSpec;
	      }
	    else
	      {
		const VersionMatch m = VolumeLayoutDetector::makeBelowMinMatch ("");
		detectedOut = m.detectedVersion;
		appliedSpecOut = m.appliedSpec;
	      }
	    return true;
	  }
      }
    if (!anySelectedOpened && versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported)
      {
	detectedOut = versionMatch_.detectedVersion;
	appliedSpecOut = versionMatch_.appliedSpec;
	return true;
      }
    return false;
  }

  std::string VolumeRepository::unsupportedBannerSelected (const VolIdFilter &filter) const
  {
    std::string det;
    std::string spec;
    if (!unsupportedInfoSelected (filter, det, spec))
      {
	return {};
      }
    return VolumeLayoutDetector::unsupportedBanner (det, spec);
  }

  void VolumeRepository::warnIfUnsupported (const VolIdFilter &filter) const
  {
    std::string det;
    std::string spec;
    if (unsupportedInfoSelected (filter, det, spec))
      {
	std::fprintf (stderr, "volmap: WARNING: %s\n",
		      VolumeLayoutDetector::unsupportedBanner (det, spec).c_str ());
      }
  }

  bool VolumeRepository::openVolume (const std::string &path, OpenError &errOut, bool quiet, bool fromVinf,
				       int expectedVolId)
  {
    if (count () > kMaxVolId)
      {
	if (!volLimitWarned_)
	  {
	    volLimitWarned_ = true;
	    if (!quiet)
	      {
		std::fprintf (stderr,
			      "volmap: more than %d volumes - the rest are not shown, so the totals are partial\n",
			      kMaxVolId + 1);
	      }
	  }
	errOut.cause = SkipCause::Unreadable;
	errOut.message = "more than " + std::to_string (kMaxVolId + 1) + " volumes";
	return false;
      }

    auto vol = std::make_unique<Volume> (path, fdCache_);
    if (!vol->openAndParse (layout_, versionMatch_, expectedVolId, errOut))
      {
	return false;
      }
    if (!fromVinf && !vol->isTempPurpose ())
      {
	if (vol->isUnsupportedVersion ())
	  {
	    errOut.cause = SkipCause::Unsupported;
	    errOut.message = "unsupported volume version (temp purpose unverified)";
	  }
	else
	  {
	    errOut.message.clear ();
	  }
	return false;
      }
    if (expectedVolId >= 0 && static_cast<int> (vol->volId ()) != expectedVolId)
      {
	errOut.cause = SkipCause::Damaged;
	errOut.message = "header volid " + std::to_string (vol->volId ()) + " does not match "
			 + (fromVinf ? "vinf entry " : "temp filename volid ") + std::to_string (expectedVolId);
	return false;
      }
    if (findByVolId (vol->volId ()) != nullptr)
      {
	errOut.cause = SkipCause::Damaged;
	errOut.message = "duplicate volid " + std::to_string (vol->volId ()) + " (already opened)";
	return false;
      }
    vol->setListedInVinf (fromVinf);
    vols_.push_back (std::move (vol));
    return true;
  }

  bool VolumeRepository::resolveAndOpen (const Options &opts)
  {
    vinfPath_.clear ();
    baseDir_.clear ();
    dbName_.clear ();
    activeLogPath_.clear ();
    chainNotes_.clear ();
    tempPath_.clear ();
    singleVolumeMode_ = false;

    ResolvedInput resolved;
    if (!DatabaseConfig::resolveInput (opts.dbArg, resolved))
      {
	return false;
      }

    if (resolved.kind == ResolvedInputKind::VolumeFile)
      {
	baseDir_ = dirOfPath (resolved.path);
	VolumeChainHeader givenHdr;
	(void) VolumeLayoutDetector::readChainHeaderFromFile (resolved.path, givenHdr);

	std::string startPath = resolved.path;
	VolumeChainHeader startHdr = givenHdr;
	bool singleVolumeMode = false;

	if (givenHdr.valid && givenHdr.volid != 0)
	  {
	    std::string nm = FormatUtil::basenameOf (!givenHdr.volFullname.empty () ? givenHdr.volFullname.c_str ()
										     : resolved.path.c_str ());
	    bool tracedVol0 = false;
	    std::string cand0;
	    if (stripTrailingVolExt (nm))
	      {
		cand0 = (baseDir_ == "/") ? ("/" + nm) : (baseDir_ + "/" + nm);
		VolumeChainHeader cand0Hdr;
		if (VolumeLayoutDetector::readChainHeaderFromFile (cand0, cand0Hdr) && cand0Hdr.valid
		    && cand0Hdr.volid == 0 && dryWalkReachesTarget (cand0, cand0Hdr, baseDir_, resolved.path))
		  {
		    startPath = cand0;
		    startHdr = std::move (cand0Hdr);
		    tracedVol0 = true;
		  }
	      }
	    if (!tracedVol0)
	      {
		singleVolumeMode = true;
		singleVolumeMode_ = true;
		chainNotes_.push_back ("single volume (vol 0 not found)");
		skipped_.push_back (SkippedVolume{cand0.empty () ? std::string ("(vol 0)") : cand0, 0,
						  SkipCause::Unreadable, "vol 0 not found (single volume mode)",
						  false, {}});
	      }
	  }

	std::string dbNm = FormatUtil::basenameOf (!startHdr.volFullname.empty () ? startHdr.volFullname.c_str ()
										  : startPath.c_str ());
	if (singleVolumeMode)
	  {
	    (void) stripTrailingVolExt (dbNm);
	  }
	if (dbNm.empty ())
	  {
	    dbNm = resolved.dbName;
	  }
	dbName_ = dbNm;

	if (!opts.tempPath.empty ())
	  {
	    tempPath_ = opts.tempPath;
	  }
	else
	  {
	    (void) DatabaseConfig::readTempVolumePath (dbName_, tempPath_);
	  }

	layout_ = VolumeLayoutDetector::probeVolume (startPath);
	activeLogPath_ = (baseDir_ == "/") ? ("/" + dbName_ + "_lgat") : (baseDir_ + "/" + dbName_ + "_lgat");
	logInfo_ = DatabaseConfig::readActiveLogHeaderFromPath (activeLogPath_);
	if (logInfo_.verified || layout_ == VolumeLayout::Unknown)
	  {
	    versionMatch_ = VolumeLayoutDetector::resolveVersion (logInfo_.release);
	  }
	else
	  {
	    versionMatch_ = VersionMatch{};
	  }
	const bool unsupportedFromLog = (versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported);

	if (unsupportedFromLog)
	  {
	    layout_ = versionMatch_.appliedLayout;
	  }
	else
	  {
	    const VolumeLayout fromLog = versionMatch_.appliedLayout;
	    if (layout_ == VolumeLayout::Unknown)
	      {
		layout_ = fromLog;
	      }
	    else if (fromLog != VolumeLayout::Unknown && fromLog != layout_)
	      {
		std::fprintf (stderr, "volmap: the volumes are %s but the log says %s (release %s) - using the volumes\n",
			      VolumeLayoutDetector::layoutName (layout_), VolumeLayoutDetector::layoutName (fromLog),
			      logInfo_.release.c_str ());
	      }
	  }

	OpenError err;
	if (!openVolume (startPath, err, false, true, (givenHdr.valid && !singleVolumeMode) ? startHdr.volid : -1))
	  {
	    if (!err.message.empty ())
	      {
		std::fprintf (stderr, "volmap: %s: %s\n", startPath.c_str (), err.message.c_str ());
	      }
	    return false;
	  }

	if (!vols_.empty () && vols_.front ()->isUnsupportedVersion () && versionMatch_.relation == VersionRelation::Unknown)
	  {
	    versionMatch_ = VolumeLayoutDetector::makeBelowMinMatch (vols_.front ()->detectedVersion ());
	    layout_ = versionMatch_.appliedLayout;
	  }
	if (layout_ == VolumeLayout::Unknown && !hasUnsupportedVersion ())
	  {
	    std::fprintf (stderr,
			  "volmap: cannot determine the volume layout - assuming 10.2+ page layout;"
			  " slot-level output would be 8 bytes off on a 10.1 volume\n");
	  }

	if (!singleVolumeMode && !vols_.empty ())
	  {
	    bool chainChanged = false;
	    walkNoVinfChain (vols_.back ().get (), nullptr, false, chainChanged);
	  }

	(void) scanTempVolumes (opts.volFilter, false);
	return !vols_.empty ();
      }

    vinfPath_ = resolved.path;
    baseDir_ = dirOfPath (vinfPath_);
    dbName_ = resolved.dbName;

    std::vector<VinfEntry> entries;
    if (!DatabaseConfig::readVinfEntries (vinfPath_, entries))
      {
	return false;
      }

    /* Determine temp_volume_path: --temp-path wins, else cubrid.conf. */
    if (!opts.tempPath.empty ())
      {
	tempPath_ = opts.tempPath;
      }
    else
      {
	(void) DatabaseConfig::readTempVolumePath (dbName_, tempPath_);
      }

    if (!DatabaseConfig::findPathInVinf (vinfPath_, kActiveLogVolId, activeLogPath_))
      {
	activeLogPath_ = (baseDir_ == "/") ? ("/" + dbName_ + "_lgat") : (baseDir_ + "/" + dbName_ + "_lgat");
      }

    /* Probe layout from the first readable permanent volume before opening. */
    layout_ = VolumeLayout::Unknown;
    for (const auto &e : entries)
      {
	if (e.volid >= 0)
	  {
	    layout_ = VolumeLayoutDetector::probeVolume (e.path);
	    if (layout_ != VolumeLayout::Unknown)
	      {
		break;
	      }
	  }
      }

    logInfo_ = DatabaseConfig::readActiveLogHeader (vinfPath_);
    if (logInfo_.verified || layout_ == VolumeLayout::Unknown)
      {
	versionMatch_ = VolumeLayoutDetector::resolveVersion (logInfo_.release);
      }
    else
      {
	versionMatch_ = VersionMatch{};
      }
    const bool unsupportedFromLog = (versionMatch_.relation != VersionRelation::Unknown && !versionMatch_.supported);

    if (unsupportedFromLog)
      {
	layout_ = versionMatch_.appliedLayout;
      }
    else
      {
	const VolumeLayout fromLog = versionMatch_.appliedLayout;
	if (layout_ == VolumeLayout::Unknown)
	  {
	    layout_ = fromLog;
	  }
	else if (fromLog != VolumeLayout::Unknown && fromLog != layout_)
	  {
	    std::fprintf (stderr, "volmap: the volumes are %s but the log says %s (release %s) - using the volumes\n",
			  VolumeLayoutDetector::layoutName (layout_), VolumeLayoutDetector::layoutName (fromLog),
			  logInfo_.release.c_str ());
	  }
      }

    for (const auto &e : entries)
      {
	if (e.volid >= 0)
	  {
	    OpenError err;
	    if (!openVolume (e.path, err, false, true, e.volid))
	      {
		if (!err.message.empty ())
		  {
		    std::fprintf (stderr, "volmap: %s: %s\n", e.path.c_str (), err.message.c_str ());
		  }
		skipped_.push_back (SkippedVolume{e.path, e.volid, err.cause, err.message, false, ""});
	      }
	  }
      }

    if (!vols_.empty () && vols_.front ()->isUnsupportedVersion () && versionMatch_.relation == VersionRelation::Unknown)
      {
	versionMatch_ = VolumeLayoutDetector::makeBelowMinMatch (vols_.front ()->detectedVersion ());
	layout_ = versionMatch_.appliedLayout;
      }
    if (layout_ == VolumeLayout::Unknown && !hasUnsupportedVersion ())
      {
	std::fprintf (stderr,
		      "volmap: cannot determine the volume layout - assuming 10.2+ page layout;"
		      " slot-level output would be 8 bytes off on a 10.1 volume\n");
      }

    (void) scanTempVolumes (opts.volFilter, false);
    if (vols_.empty () && skipped_.empty ())
      {
	std::fprintf (stderr, "volmap: no volumes listed in %s\n", vinfPath_.c_str ());
	return false;
      }
    return true;
  }

  bool VolumeRepository::scanTempDir (const std::string &dir, const std::string &prefix, const VolIdFilter &filter,
				      bool quiet)
  {
    DIR *dh = opendir (dir.c_str ());
    if (dh == nullptr)
      {
	return false;
      }
    bool changed = false;
    std::vector<SkippedVolume> newSkips;
    struct dirent *de = nullptr;
    const size_t plen = prefix.size ();

    while ((de = readdir (dh)) != nullptr)
      {
	if (std::strncmp (de->d_name, prefix.c_str (), plen) != 0 || de->d_name[plen] < '0' || de->d_name[plen] > '9')
	  {
	    continue;
	  }
	char *vend = nullptr;
	errno = 0;
	const long tvolid = std::strtol (de->d_name + plen, &vend, 10);
	if (errno != 0 || vend == nullptr || *vend != '\0' || tvolid < 0 || tvolid > kMaxVolId)
	  {
	    continue;
	  }
	if (!filter.isSelected (static_cast<int> (tvolid)))
	  {
	    continue;
	  }
	const std::string tpath = dir + "/" + de->d_name;
	const std::string canonTpath = canonicalPath (tpath);
	bool have = false;
	for (const auto &vp : vols_)
	  {
	    if (canonicalPath (vp->path ()) == canonTpath || vp->volId () == tvolid)
	      {
		have = true;
		break;
	      }
	  }
	if (!have)
	  {
	    OpenError err;
	    if (openVolume (tpath, err, quiet, false, static_cast<int> (tvolid)))
	      {
		changed = true;
	      }
	    else if (!err.message.empty ())
	      {
		if (!quiet)
		  {
		    std::fprintf (stderr, "volmap: %s: %s\n", tpath.c_str (), err.message.c_str ());
		  }
		bool seen = false;
		for (const auto &sk : newSkips)
		  {
		    if (sk.path == tpath)
		      {
			seen = true;
			break;
		      }
		  }
		if (!seen)
		  {
		    newSkips.push_back (SkippedVolume{tpath, static_cast<int> (tvolid), err.cause, err.message, true, dir});
		  }
	      }
	  }
      }
    closedir (dh);
    skipped_.erase (std::remove_if (skipped_.begin (), skipped_.end (),
				    [&dir] (const SkippedVolume &sk) {
				      return sk.fromTempScan && sk.scanDir == dir;
				    }),
		    skipped_.end ());
    for (auto &nsk : newSkips)
      {
	bool seen = false;
	for (const auto &sk : skipped_)
	  {
	    if (sk.path == nsk.path)
	      {
		seen = true;
		break;
	      }
	  }
	if (!seen)
	  {
	    skipped_.push_back (std::move (nsk));
	  }
      }
    return changed;
  }

  bool VolumeRepository::scanTempVolumes (const VolIdFilter &filter, bool quiet)
  {
    if (baseDir_.empty () || dbName_.empty ())
      {
	return false;
      }
    const std::string &dirp = baseDir_;
    const std::string prefix = dbName_ + "_t";
    const size_t plen = prefix.size ();

    std::string live = dirp;
    std::string other;
    if (!tempPath_.empty () && !FormatUtil::sameDir (tempPath_.c_str (), dirp.c_str ()))
      {
	live = tempPath_;
	other = dirp;
      }

    bool changed = false;
    for (size_t vi = 0; vi < vols_.size ();)
      {
	const Volume &vol = *vols_[vi];
	const char *b = FormatUtil::basenameOf (vol.path ().c_str ());
	bool drop = false;

	if (!vol.isListedInVinf () && vol.isTempPurpose ()
	    && std::strncmp (b, prefix.c_str (), plen) == 0 && b[plen] >= '0' && b[plen] <= '9')
	  {
	    struct stat st;
	    drop = (stat (vol.path ().c_str (), &st) != 0 || !vol.sameInode (st));
	    if (!drop && !other.empty ())
	      {
		const size_t vslash = vol.path ().rfind ('/');
		const std::string vdir = (vslash == std::string::npos) ? "." : vol.path ().substr (0, vslash);
		const std::string lpath = live + "/" + b;
		if (!FormatUtil::sameDir (vdir.c_str (), live.c_str ()) && access (lpath.c_str (), R_OK) == 0)
		  {
		    drop = true;
		  }
	      }
	  }

	if (drop)
	  {
	    vols_.erase (vols_.begin () + static_cast<ptrdiff_t> (vi));
	    changed = true;
	    continue;
	  }
	vi++;
      }

    if (scanTempDir (live, prefix, filter, quiet))
      {
	changed = true;
      }
    if (!other.empty () && scanTempDir (other, prefix, filter, quiet))
      {
	changed = true;
      }
    if (changed && fdCache_.isPinned ())
      {
	pinAllFds ();
      }
    return changed;
  }

  void VolumeRepository::eraseNonTempSkip (int volid)
  {
    skipped_.erase (std::remove_if (skipped_.begin (), skipped_.end (),
				    [volid] (const SkippedVolume &sk) {
				      return !sk.fromTempScan && sk.listedVolId == volid;
				    }),
		    skipped_.end ());
  }

  void VolumeRepository::recordNonTempSkip (const SkippedVolume &sk)
  {
    for (auto &existing : skipped_)
      {
	if (!existing.fromTempScan && existing.listedVolId == sk.listedVolId)
	  {
	    existing = sk;
	    return;
	  }
      }
    skipped_.push_back (sk);
  }

  void VolumeRepository::eraseChainNotesForVol (int volid)
  {
    const std::string brokenPrefix = "chain broken at vol " + std::to_string (volid) + ":";
    chainNotes_.erase (std::remove_if (chainNotes_.begin (), chainNotes_.end (),
				       [&brokenPrefix] (const std::string &note) {
					 return note.compare (0, brokenPrefix.size (), brokenPrefix) == 0;
				       }),
		       chainNotes_.end ());
  }

  void VolumeRepository::appendChainNoteUnique (const std::string &note)
  {
    if (std::find (chainNotes_.begin (), chainNotes_.end (), note) == chainNotes_.end ())
      {
	chainNotes_.push_back (note);
      }
  }

  void VolumeRepository::walkNoVinfChain (Volume *lastPerm, const VolIdFilter *filter, bool quiet, bool &changedOut)
  {
    if (lastPerm == nullptr || vols_.empty ())
      {
	return;
      }
    const bool relocated = isVolumeRelocated (vols_.front ()->path (), vols_.front ()->volFullname ());
    VolumeChainHeader cur;
    std::vector<char> p0 (static_cast<size_t> (std::max<int> (4096, lastPerm->ioPageSize ())));
    if (!lastPerm->readIoPage (0, p0.data ()) || !VolumeLayoutDetector::parseChainHeader (p0.data (), p0.size (), cur))
      {
	return;
      }

    std::vector<INT16> seen;
    for (const auto &v : vols_)
      {
	seen.push_back (v->volId ());
      }
    int hops = 0;
    while (cur.valid && cur.nextVolId >= 0 && seen.size () < static_cast<size_t> (kMaxChainHops)
	   && hops < kMaxChainHops)
      {
	hops++;
	const INT16 nextId = cur.nextVolId;
	const std::string storedNext = cur.nextVolFullname;
	if (std::find (seen.begin (), seen.end (), nextId) != seen.end ())
	  {
	    break;
	  }
	seen.push_back (nextId);
	if (findByVolId (nextId) != nullptr)
	  {
	    break;
	  }
	if (storedNext.empty ())
	  {
	    appendChainNoteUnique ("chain broken at vol " + std::to_string (nextId) + ": (empty header path)");
	    recordNonTempSkip (SkippedVolume{"(empty header path)", static_cast<int> (nextId), SkipCause::Unreadable,
					     "chain broken: empty next volume path in header", false, {}});
	    break;
	  }
	std::string nextPath;
	bool usedFb = false;
	if (!resolveChainTarget (storedNext, baseDir_, relocated, nextPath, usedFb))
	  {
	    appendChainNoteUnique ("chain broken at vol " + std::to_string (nextId) + ": " + storedNext);
	    recordNonTempSkip (SkippedVolume{storedNext, static_cast<int> (nextId), SkipCause::Unreadable,
					     "chain broken: volume file not found", false, {}});
	    break;
	  }
	if (usedFb)
	  {
	    appendChainNoteUnique ("chain: vol " + std::to_string (nextId) + " using basename fallback " + nextPath
				   + " (header: " + storedNext + ")");
	  }
	if (filter != nullptr && filter->isEnabled () && !filter->isSelected (nextId))
	  {
	    if (!VolumeLayoutDetector::readChainHeaderFromFile (nextPath, cur))
	      {
		break;
	      }
	    continue;
	  }
	OpenError nerr;
	if (!openVolume (nextPath, nerr, quiet, true, nextId))
	  {
	    const std::string msg = nerr.message.empty () ? "cannot open chained volume" : nerr.message;
	    appendChainNoteUnique ("chain broken at vol " + std::to_string (nextId) + ": " + nextPath
				   + (nerr.message.empty () ? "" : (" (" + nerr.message + ")")));
	    recordNonTempSkip (SkippedVolume{nextPath, static_cast<int> (nextId), nerr.cause, msg, false, {}});
	    break;
	  }
	eraseNonTempSkip (static_cast<int> (nextId));
	eraseChainNotesForVol (static_cast<int> (nextId));
	changedOut = true;
	const Volume &opened = *vols_.back ();
	cur = VolumeChainHeader{};
	cur.valid = true;
	cur.volid = opened.volId ();
	cur.nextVolId = opened.nextVolId ();
	cur.volFullname = opened.volFullname ();
	cur.nextVolFullname = opened.nextVolFullname ();
      }
    if (cur.valid && cur.nextVolId >= 0 && seen.size () >= static_cast<size_t> (kMaxChainHops)
	&& std::find (seen.begin (), seen.end (), cur.nextVolId) == seen.end ())
      {
	appendChainNoteUnique ("chain truncated at " + std::to_string (kMaxChainHops) + " volumes");
      }
  }

  bool VolumeRepository::rescanLiveVolumes (const VolIdFilter &filter, bool quiet, bool &permInodeChangedOut)
  {
    permInodeChangedOut = false;
    bool changed = false;

    if (!vinfPath_.empty ())
      {
	std::vector<VinfEntry> entries;
	if (DatabaseConfig::readVinfEntries (vinfPath_, entries, quiet))
	  {
	    std::vector<int> listedIds;
	    listedIds.reserve (entries.size ());
	    for (const auto &e : entries)
	      {
		if (e.volid < 0 || (filter.isEnabled () && !filter.isSelected (e.volid)))
		  {
		    continue;
		  }
		listedIds.push_back (e.volid);
		if (findByVolId (static_cast<INT16> (e.volid)) != nullptr)
		  {
		    eraseNonTempSkip (e.volid);
		    continue;
		  }
		OpenError err;
		if (openVolume (e.path, err, quiet, true, e.volid))
		  {
		    eraseNonTempSkip (e.volid);
		    changed = true;
		  }
		else
		  {
		    recordNonTempSkip (SkippedVolume{e.path, e.volid, err.cause, err.message, false, ""});
		  }
	      }
	    skipped_.erase (std::remove_if (skipped_.begin (), skipped_.end (),
					    [&listedIds] (const SkippedVolume &sk) {
					      if (sk.fromTempScan)
						{
						  return false;
						}
					      return std::find (listedIds.begin (), listedIds.end (), sk.listedVolId)
						     == listedIds.end ();
					    }),
			    skipped_.end ());
	  }
	for (const auto &v : vols_)
	  {
	    if (!v->isListedInVinf ())
	      {
		continue;
	      }
	    struct stat st{};
	    if (stat (v->path ().c_str (), &st) != 0 || !v->sameInode (st))
	      {
		permInodeChangedOut = true;
		break;
	      }
	  }
      }
    else
      {
	Volume *lastPerm = nullptr;
	for (const auto &v : vols_)
	  {
	    if (!v->isListedInVinf ())
	      {
		continue;
	      }
	    lastPerm = v.get ();
	    struct stat st{};
	    if (stat (v->path ().c_str (), &st) != 0 || !v->sameInode (st))
	      {
		permInodeChangedOut = true;
	      }
	  }
	if (lastPerm != nullptr && !singleVolumeMode_)
	  {
	    walkNoVinfChain (lastPerm, &filter, quiet, changed);
	  }
      }

    if (scanTempVolumes (filter, quiet))
      {
	changed = true;
      }
    if (changed && fdCache_.isPinned ())
      {
	pinAllFds ();
      }
    return changed;
  }

  bool VolumeRepository::validateRequestedVolumes (const VolIdFilter &filter) const
  {
    if (!filter.isEnabled ())
      {
	return true;
      }
    bool ok = true;
    for (int reqId : filter.requestedIds ())
      {
	bool found = (findByVolId (static_cast<INT16> (reqId)) != nullptr);
	if (!found)
	  {
	    for (const auto &sk : skipped_)
	      {
		if (sk.listedVolId == reqId)
		  {
		    found = true;
		    break;
		  }
	      }
	  }
	if (!found)
	  {
	    std::fprintf (stderr, "volmap: -V: volume id %d does not exist in this database\n", reqId);
	    ok = false;
	  }
      }
    return ok;
  }

  void VolumeRepository::pinAllFds ()
  {
    fdCache_.setPinned (true);
    for (auto &v : vols_)
      {
	if (v->isTempPurpose ())
	  {
	    fdCache_.release (*v);
	    continue;
	  }
	(void) v->fd ();
      }
  }

  Volume *VolumeRepository::findByVolId (INT16 volid) noexcept
  {
    for (auto &v : vols_)
      {
	if (v->volId () == volid)
	  {
	    return v.get ();
	  }
      }
    return nullptr;
  }

  const Volume *VolumeRepository::findByVolId (INT16 volid) const noexcept
  {
    for (const auto &v : vols_)
      {
	if (v->volId () == volid)
	  {
	    return v.get ();
	  }
      }
    return nullptr;
  }

  int VolumeRepository::maxIoPageSize () const noexcept
  {
    int m = 0;
    for (const auto &v : vols_)
      {
	m = std::max (m, static_cast<int> (v->ioPageSize ()));
      }
    return (m > 0) ? m : (64 * 1024);
  }

  int VolumeRepository::skippedSelectedCount (const VolIdFilter &filter) const noexcept
  {
    int n = 0;
    for (const auto &sk : skipped_)
      {
	if (filter.isSelected (sk.listedVolId))
	  {
	    n++;
	  }
      }
    return n;
  }
} // namespace cub_volmap
