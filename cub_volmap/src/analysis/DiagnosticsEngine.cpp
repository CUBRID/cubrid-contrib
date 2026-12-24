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

#include "analysis/DiagnosticsEngine.hpp"
#include "analysis/FragmentationAnalyzer.hpp"
#include "core/FormatUtil.hpp"
#include "monitor/DiskIoMonitor.hpp"

#include <cstdarg>
#include <cstdio>
#include <string>

namespace cub_volmap
{
  namespace
  {
    __attribute__ ((format (printf, 1, 2)))
    std::string formatDynamic (const char *fmt, ...)
    {
      va_list ap1;
      va_start (ap1, fmt);
      va_list ap2;
      va_copy (ap2, ap1);
      const int needed = std::vsnprintf (nullptr, 0, fmt, ap1);
      va_end (ap1);
      if (needed < 0)
	{
	  va_end (ap2);
	  return {};
	}
      std::string out (static_cast<size_t> (needed), '\0');
      std::vsnprintf (&out[0], static_cast<size_t> (needed) + 1, fmt, ap2);
      va_end (ap2);
      return out;
    }
  } // namespace
  bool DiagnosticReport::shouldExit2 (const Options &opts) const noexcept
  {
    if (opts.check)
      {
	return !findings.empty ();
      }
    if (opts.warnIdlePct > 0)
      {
	return hasIdleOverThreshold;
      }
    return false;
  }

  DiagnosticReport DiagnosticsEngine::evaluate (const Options &opts, VolumeRepository &vols, FileRegistry &files,
						const BufferPoolSnapshot &bufmap, RecordInspector &inspector,
						long sweepLeft, long dupSectorClaims, int firstDupVol,
						long firstDupSect)
  {
    DiagnosticReport report;

    /* 0. Out-of-range volume version note (never a corruption finding). */
    std::string unsupportedDet;
    std::string unsupportedSpec;
    if (vols.unsupportedInfoSelected (opts.volFilter, unsupportedDet, unsupportedSpec))
      {
	const std::string msg = VolumeLayoutDetector::unsupportedBanner (unsupportedDet, unsupportedSpec);
	std::string j = formatDynamic (
	    "{\"note\": \"unsupported_volume_version\", \"detected_version\": \"%s\", \"applied_spec\": \"%s\","
	    " \"message\": \"%s\"}",
	    FormatUtil::jsonEscape (unsupportedDet).c_str (), FormatUtil::jsonEscape (unsupportedSpec).c_str (),
	    FormatUtil::jsonEscape (msg).c_str ());
	report.notes.push_back (DiagnosticItem{"unsupported_volume_version", std::move (j), msg});
      }

    /* 1. Skipped volumes with damaged or unrecognized headers. */
    for (const auto &sk : vols.skipped ())
      {
	if (!opts.volFilter.isSelected (sk.listedVolId))
	  {
	    continue;
	  }
	const std::string ep = FormatUtil::jsonEscape (sk.path);
	const std::string er = FormatUtil::jsonEscape (sk.reason);
	if (sk.cause == SkipCause::Damaged)
	  {
	    std::string j = formatDynamic (
		"{\"finding\": \"volume_header_damaged\", \"listed_volid\": %d, \"path\": \"%s\", \"reason\": \"%s\"}",
		sk.listedVolId, ep.c_str (), er.c_str ());
	    std::string h = formatDynamic (
		"[vol %d] %s: %s - volume not shown, its header is not a valid volume header",
		sk.listedVolId, sk.path.c_str (), sk.reason.c_str ());
	    report.findings.push_back (DiagnosticItem{"volume_header_damaged", std::move (j), std::move (h)});
	  }
	else if (sk.cause == SkipCause::Unrecognized)
	  {
	    std::string j = formatDynamic (
		"{\"finding\": \"volume_header_unrecognized\", \"listed_volid\": %d, \"path\": \"%s\", \"reason\": \"%s\"}",
		sk.listedVolId, ep.c_str (), er.c_str ());
	    std::string h = formatDynamic (
		"[vol %d] %s: %s - volume not shown, a CUBRID volume header volmap cannot read",
		sk.listedVolId, sk.path.c_str (), sk.reason.c_str ());
	    report.findings.push_back (DiagnosticItem{"volume_header_unrecognized", std::move (j), std::move (h)});
	  }
      }

    /* 2. Per-volume findings and notes. */
    for (int vi = 0; vi < vols.count (); vi++)
      {
	Volume &vol = vols.at (vi);
	if (!opts.volFilter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	/* Skip integrity findings on out-of-range volume versions (notes[] only, exit 3). */
	if (vol.isUnsupportedVersion ())
	  {
	    if (vol.tdePages () > 0)
	      {
		std::string j = formatDynamic ("{\"note\": \"tde_encrypted_pages\", \"volid\": %d, \"sampled\": %ld}",
					       static_cast<int> (vol.volId ()), vol.tdePages ());
		std::string h = formatDynamic (
		    "[vol %d] TDE-encrypted pages (%ld sampled) - contents not interpretable without the key; not a finding",
		    static_cast<int> (vol.volId ()), vol.tdePages ());
		report.notes.push_back (DiagnosticItem{"tde_encrypted_pages", std::move (j), std::move (h)});
	      }
	    continue;
	  }

	const auto &r = vol.read ();
	long unknown = 0, firstUnknown = -1;
	long res = 0;
	int64_t alloc = 0;
	long fswitch = 0;

	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    const size_t idx = static_cast<size_t> (s);
	    res += r.stab[idx];
	    alloc += r.alloc[idx];
	    if (r.stab[idx] && r.owner[idx] < 0 && !vol.isSystemSector (s))
	      {
		if (firstUnknown < 0)
		  {
		    firstUnknown = s;
		  }
		unknown++;
	      }
	    if (s > 0 && r.owner[idx] >= 0 && r.owner[idx - 1] >= 0 && r.owner[idx] != r.owner[idx - 1])
	      {
		fswitch++;
	      }
	  }

	if (unknown > 0)
	  {
	    if (sweepLeft > 0)
	      {
		std::string j = formatDynamic (
		    "{\"note\": \"sweep_skipped\", \"volid\": %d, \"count\": %ld, \"first_sectid\": %ld}",
		    static_cast<int> (vol.volId ()), unknown, firstUnknown);
		std::string h = formatDynamic (
		    "[vol %d] %ld reserved sectors unprobed (first sectid %ld;"
		    " pass-1 sweep skipped - rerun with --full-sweep to inspect)",
		    static_cast<int> (vol.volId ()), unknown, firstUnknown);
		report.notes.push_back (DiagnosticItem{"sweep_skipped", std::move (j), std::move (h)});
	      }
	    else
	      {
		std::string j = formatDynamic (
		    "{\"finding\": \"unknown_owner_sectors\", \"volid\": %d, \"count\": %ld, \"first_sectid\": %ld}",
		    static_cast<int> (vol.volId ()), unknown, firstUnknown);
		std::string h = formatDynamic (
		    "[vol %d] reserved sectors with no owning file: %ld (first sectid %ld) - tracker/page mismatch?",
		    static_cast<int> (vol.volId ()), unknown, firstUnknown);
		report.findings.push_back (DiagnosticItem{"unknown_owner_sectors", std::move (j), std::move (h)});
	      }
	  }

	if (alloc > static_cast<int64_t> (res) * kSectNPages)
	  {
	    std::string j = formatDynamic ("{\"finding\": \"alloc_exceeds_reserved\", \"volid\": %d}",
					   static_cast<int> (vol.volId ()));
	    std::string h = formatDynamic (
		"[vol %d] allocated pages exceed reserved pages - live-volume snapshot skew (rerun/refresh)",
		static_cast<int> (vol.volId ()));
	    report.findings.push_back (DiagnosticItem{"alloc_exceeds_reserved", std::move (j), std::move (h)});
	  }

	/* Temporary-purpose volumes are not compaction/reclamation targets and are excluded from --warn-idle. */
	if (opts.warnIdlePct > 0 && res > 0 && !vol.isTempPurpose ())
	  {
	    const double ip = 100.0 * (1.0 - static_cast<double> (alloc) / (static_cast<double> (res) * kSectNPages));
	    if (ip >= static_cast<double> (opts.warnIdlePct))
	      {
		std::string j = formatDynamic (
		    "{\"finding\": \"idle_over_threshold\", \"volid\": %d, \"idle_pct\": %.2f, \"threshold\": %d}",
		    static_cast<int> (vol.volId ()), ip, opts.warnIdlePct);
		std::string h = formatDynamic (
		    "[vol %d] idle space %.2f%% exceeds --warn-idle=%d - reserved-but-unused space worth reclaiming",
		    static_cast<int> (vol.volId ()), ip, opts.warnIdlePct);
		report.findings.push_back (DiagnosticItem{"idle_over_threshold", std::move (j), std::move (h)});
		report.hasIdleOverThreshold = true;
	      }
	  }

	if (vol.tdePages () > 0)
	  {
	    std::string j = formatDynamic ("{\"note\": \"tde_encrypted_pages\", \"volid\": %d, \"sampled\": %ld}",
					   static_cast<int> (vol.volId ()), vol.tdePages ());
	    std::string h = formatDynamic (
		"[vol %d] TDE-encrypted pages (%ld sampled) - contents not interpretable without the key; not a finding",
		static_cast<int> (vol.volId ()), vol.tdePages ());
	    report.notes.push_back (DiagnosticItem{"tde_encrypted_pages", std::move (j), std::move (h)});
	  }

	if (!vol.isTempPurpose () && res >= 1000 && static_cast<int64_t> (fswitch) * 100 > static_cast<int64_t> (res) * 2)
	  {
	    const double pct = 100.0 * static_cast<double> (fswitch) / static_cast<double> (res);
	    const int rot = DiskIoMonitor::mediaRotational (vol.path ().c_str ());
	    const char *mnote = DiskIoMonitor::mediaNote (rot);
	    std::string j = formatDynamic (
		"{\"finding\": \"fragmentation\", \"volid\": %d, \"pct\": %.2f,"
		" \"owner_switches\": %ld, \"sectors_reserved\": %ld,"
		" \"media_rotational\": %d, \"media_note\": \"%s\"}",
		static_cast<int> (vol.volId ()), pct, fswitch, res, rot, mnote);
	    std::string h = formatDynamic (
		"[vol %d] fragmentation %.2f%% (%ld owner switches / %ld reserved sectors)"
		" - see compaction_priority for which objects are interleaved [rotational=%d: %s]",
		static_cast<int> (vol.volId ()), pct, fswitch, res, rot, mnote);
	    report.findings.push_back (DiagnosticItem{"fragmentation", std::move (j), std::move (h)});

	    const auto frags = FragmentationAnalyzer::analyzeVolume (vol, files);
	    int emitted = 0;
	    for (size_t t = 0; t < frags.size () && emitted < 2; t++)
	      {
		if (frags[t].extents <= 1)
		  {
		    break;
		  }
		if (frags[t].peerIdx < 0)
		  {
		    continue;
		  }
		emitted++;
		const std::string lab = inspector.fileLabel (frags[t].fileIdx);
		const std::string plab = inspector.fileLabel (frags[t].peerIdx);
		const std::string elab = FormatUtil::jsonEscape (lab);
		const std::string eplab = FormatUtil::jsonEscape (plab);
		std::string jf = formatDynamic (
		    "{\"finding\": \"fragmented_object\", \"volid\": %d, \"object\": \"%s\","
		    " \"sectors\": %ld, \"extents\": %ld, \"interleaved_with\": \"%s\", \"boundaries\": %ld}",
		    static_cast<int> (vol.volId ()), elab.c_str (), frags[t].sectors, frags[t].extents,
		    eplab.c_str (), frags[t].peerBoundaries);
		std::string hf = formatDynamic (
		    "[vol %d] '%s' occupies %ld sectors in %ld extents, interleaved with '%s' at %ld boundaries [%s]",
		    static_cast<int> (vol.volId ()), lab.c_str (), frags[t].sectors, frags[t].extents,
		    plab.c_str (), frags[t].peerBoundaries, mnote);
		report.findings.push_back (DiagnosticItem{"fragmented_object", std::move (jf), std::move (hf)});
	      }
	  }

	if (bufmap.isLoaded () && vol.bufmap ().available () && !vol.isTempPurpose ()
	    && !(sweepLeft > 0 && unknown > 0))
	  {
	    const auto &bm = vol.bufmap ();
	    const long npv = vol.totalPages ();
	    long unalloc = 0, first = -1;
	    for (long p = 0; p < npv; p++)
	      {
		if (bm.bufpg[static_cast<size_t> (p)] != 0 && p > static_cast<long> (vol.sysLastPage ())
		    && !vol.isPageAllocated (p))
		  {
		    if (first < 0)
		      {
			first = p;
		      }
		    unalloc++;
		  }
	      }
	    if (unalloc > 0 && bm.total >= 64 && static_cast<int64_t> (unalloc) * 10 > static_cast<int64_t> (bm.total) * 9)
	      {
		std::string j = formatDynamic (
		    "{\"finding\": \"bufmap_snapshot_mismatch\", \"volid\": %d, \"unallocated\": %ld, \"buffered\": %ld, \"first_pageid\": %ld}",
		    static_cast<int> (vol.volId ()), unalloc, bm.total, first);
		std::string h = formatDynamic (
		    "[vol %d] %ld of %ld buffered pages are not allocated on disk (first page %ld) - stale or mismatched --bufmap snapshot",
		    static_cast<int> (vol.volId ()), unalloc, bm.total, first);
		report.findings.push_back (DiagnosticItem{"bufmap_snapshot_mismatch", std::move (j), std::move (h)});
	      }
	  }

	if (vol.deep ().corruptPages > 0)
	  {
	    std::string j = formatDynamic ("{\"finding\": \"corrupt_slotted_page\", \"volid\": %d, \"count\": %lld}",
					   static_cast<int> (vol.volId ()),
					   static_cast<long long> (vol.deep ().corruptPages));
	    std::string h = formatDynamic (
		"[vol %d] %lld allocated slotted pages failed SPAGE_HEADER self-check (--deep)",
		static_cast<int> (vol.volId ()), static_cast<long long> (vol.deep ().corruptPages));
	    report.findings.push_back (DiagnosticItem{"corrupt_slotted_page", std::move (j), std::move (h)});
	  }
      }

    /* 3. Global discovery anomalies (skipped on out-of-range volume versions). */
    if (!vols.hasUnsupportedVersion ())
      {
	if (dupSectorClaims > 0)
	  {
	    std::string j = formatDynamic (
		"{\"finding\": \"duplicate_sector_owner\", \"count\": %ld, \"first_volid\": %d, \"first_sectid\": %ld}",
		dupSectorClaims, firstDupVol, firstDupSect);
	    std::string h = formatDynamic (
		"[discovery] %ld sector ownership conflict(s) (first vol %d sect %ld) - two files claim the same sector",
		dupSectorClaims, firstDupVol, firstDupSect);
	    report.findings.push_back (DiagnosticItem{"duplicate_sector_owner", std::move (j), std::move (h)});
	  }

	if (files.overflowed ())
	  {
	    std::string j = formatDynamic ("{\"finding\": \"file_limit_exceeded\", \"limit\": %d}", kMaxFiles);
	    std::string h = formatDynamic (
		"[discovery] database exceeds %d files - remaining files omitted and their sectors appear unowned",
		kMaxFiles);
	    report.findings.push_back (DiagnosticItem{"file_limit_exceeded", std::move (j), std::move (h)});
	  }

	/* 4. Stale file entries. */
	for (int fi = 0; fi < files.count (); fi++)
	  {
	    const FileEntry &f = files[fi];
	    if (f.sectorsSeen == 0 && f.nSectorTotal > 0 && opts.volFilter.isSelected (f.vfid.volid))
	      {
		std::string j = formatDynamic ("{\"finding\": \"stale_file_entry\", \"vfid\": \"%d|%d\"}",
					       static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid));
		std::string h = formatDynamic (
		    "[file %d|%d] header exists but no sectors matched - dropped/reused during scan",
		    static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid));
		report.findings.push_back (DiagnosticItem{"stale_file_entry", std::move (j), std::move (h)});
	      }
	  }
      }

    return report;
  }
} // namespace cub_volmap
