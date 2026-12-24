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

#include "render/JsonReporter.hpp"
#include "analysis/FragmentationAnalyzer.hpp"
#include "core/FormatUtil.hpp"

#include <ctime>

namespace cub_volmap
{
  JsonReporter::JsonReporter (const Options &opts, VolumeRepository &vols, FileRegistry &files,
			      const FileDiscovery &discovery, const BufferPoolSnapshot &bufmap,
			      const ProcessMonitor &proc, DiskIoMonitor &io, RecordInspector &inspector)
    : opts_ (opts), vols_ (vols), files_ (files), discovery_ (discovery), bufmap_ (bufmap),
      proc_ (proc), io_ (io), inspector_ (inspector)
  {
  }

  DiagnosticReport JsonReporter::emit (FILE *fp)
  {
    const time_t now = std::time (nullptr);
    struct tm tmv;
    char ts[32] = "";
    if (localtime_r (&now, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%Y-%m-%d %H:%M:%S", &tmv);
      }

    const auto &lg = vols_.logInfo ();
    std::fprintf (fp, "{\n  \"db\": \"%s\", \"tool\": \"volmap\", \"schema_version\": %d, \"timestamp\": \"%s\",\n"
		      "  \"release\": \"%s\", \"shutdown_state\": \"%s\",\n",
		  FormatUtil::jsonEscape (opts_.dbName.empty () ? opts_.dbArg : opts_.dbName).c_str (), kJsonSchemaVersion, ts,
		  FormatUtil::jsonEscape (lg.release).c_str (), lg.shutdownName ());

    std::fprintf (fp, "  \"discovery\": {\"tracker\": \"%s\", \"tracker_files\": %d, \"probed_sectors\": %ld, \"reason\": \"%s\"},\n",
		  discovery_.trackerState () == 1 ? "read" : discovery_.noTracker () ? "off" : "unreadable",
		  discovery_.trackerState () == 1 ? discovery_.filesTracked () : 0,
		  discovery_.probeSectors (), FormatUtil::jsonEscape (discovery_.trackerWhy ()).c_str ());

    io_.finishBatchWindow (proc_.snapshot ().serverPid);
    const auto &ps = proc_.snapshot ();
    const std::string detail = proc_.serverStateDetail (lg.shutdownState);
    std::fprintf (fp, "  \"server\": {\"state\": \"%s\", \"state_detail\": ",
		  FormatUtil::jsonEscape (proc_.serverStateName ()).c_str ());
    if (detail.empty ())
      {
	std::fprintf (fp, "null");
      }
    else
      {
	std::fprintf (fp, "\"%s\"", FormatUtil::jsonEscape (detail).c_str ());
      }
    std::fprintf (fp, ", \"pid\": %ld, \"registered\": %s, \"up_sec\": %ld, \"log_lock_pid\": %ld},\n",
		  static_cast<long> (ps.serverPid),
		  (ps.serverPid <= 0 || ps.serverRegistered == -1) ? "null" : (ps.serverRegistered == 1 ? "true" : "false"),
		  ps.serverPid > 0 ? ps.serverElapsed : -1L, static_cast<long> (ps.logLockPid));

    if (!ps.util.empty ())
      {
	std::fprintf (fp, "  \"maintenance\": {\"utility\": \"%s\", \"pid\": %ld, \"elapsed_sec\": %ld},\n",
		      FormatUtil::jsonEscape (ps.util).c_str (), static_cast<long> (ps.utilPid), ps.utilElapsed);
      }
    else
      {
	std::fprintf (fp, "  \"maintenance\": null,\n");
      }

    if (io_.hasSample ())
      {
	std::fprintf (fp, "  \"disk\": {\"device\": \"%s\", \"busy_pct\": %.1f, \"mb_s\": %.1f, \"server_mb_s\": ",
		      FormatUtil::jsonEscape (io_.deviceName ()).c_str (), io_.utilPct (), io_.mbPerSec ());
	if (io_.hasServerIo ())
	  {
	    std::fprintf (fp, "%.1f},\n", io_.serverMbPerSec ());
	  }
	else
	  {
	    std::fprintf (fp, "null},\n");
	  }
      }
    else if (io_.hasServerIo ())
      {
	std::fprintf (fp, "  \"disk\": {\"device\": null, \"busy_pct\": null, \"mb_s\": null, \"server_mb_s\": %.1f},\n",
		      io_.serverMbPerSec ());
      }
    else
      {
	std::fprintf (fp, "  \"disk\": null,\n");
      }

    /* Chain notes */
    std::fprintf (fp, "  \"chain_notes\": [");
    const auto &cnotes = vols_.chainNotes ();
    for (size_t ci = 0; ci < cnotes.size (); ++ci)
      {
	std::fprintf (fp, "%s\"%s\"", ci ? ", " : "", FormatUtil::jsonEscape (cnotes[ci]).c_str ());
      }
    std::fprintf (fp, "],\n");

    /* Volumes */
    std::fprintf (fp, "  \"volumes\": [\n");
    int nvolSelected = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	if (opts_.volFilter.isSelected (vols_.at (vi).volId ()))
	  {
	    nvolSelected++;
	  }
      }
    int nvolPrinted = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &vol = vols_.at (vi);
	if (!opts_.volFilter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	const auto &r = vol.read ();
	long res = 0, unknown = 0, unverifiedOwners = 0, switches = 0;
	int64_t alloc = 0;
	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    const size_t sid = static_cast<size_t> (s);
	    res += r.stab[sid];
	    alloc += r.alloc[sid];
	    if (r.stab[sid] && r.owner[sid] < 0 && !vol.isSystemSector (s))
	      {
		unknown++;
	      }
	    if (sid < r.ownerUnverified.size () && r.ownerUnverified[sid] != 0)
	      {
		unverifiedOwners++;
	      }
	    if (s > 0 && r.owner[sid] >= 0 && r.owner[sid - 1] >= 0 && r.owner[sid] != r.owner[sid - 1])
	      {
		switches++;
	      }
	  }

	const bool stabTrusted = !vol.stabOutOfRange ();
	const int64_t idleRaw = static_cast<int64_t> (res) * kSectNPages - alloc;
	const int64_t idleClamped = (idleRaw > 0) ? idleRaw : 0;
	const double idlePct = (res > 0) ? (100.0 * static_cast<double> (idleClamped) / static_cast<double> (static_cast<int64_t> (res) * kSectNPages)) : 0.0;
	const double fragPct = (res > 0) ? (100.0 * static_cast<double> (switches) / static_cast<double> (res)) : 0.0;
	const auto &bm = vol.bufmap ();

	std::fprintf (fp,
		      "    {\"volid\": %d, \"path\": \"%s\", \"purpose\": \"%s\", \"iopagesize\": %d,"
		      " \"storage_format\": %d, \"stab_trusted\": %s,"
		      " \"sectors_total\": %d, ",
		      static_cast<int> (vol.volId ()), FormatUtil::jsonEscape (vol.path ()).c_str (),
		      vol.isPurposeUnknown () ? "unknown" : (vol.isTempPurpose () ? "temporary" : "permanent"),
		      static_cast<int> (vol.ioPageSize ()),
		      static_cast<int> (vol.storageFormat ()), stabTrusted ? "true" : "false", vol.nSectTotal ());
	if (stabTrusted)
	  {
	    std::fprintf (fp,
			  "\"sectors_reserved\": %ld, \"pages_allocated\": %lld,"
			  " \"owner_switches\": %ld, \"unknown_sectors\": %ld,"
			  " \"unverified_owner_sectors\": %ld, \"tde_pages_probed\": %ld,"
			  " \"idle_pages\": %lld, \"idle_pct\": %.3f, \"fragmentation_pct\": %.3f,",
			  res, static_cast<long long> (alloc), switches, unknown, unverifiedOwners, vol.tdePages (),
			  static_cast<long long> (idleClamped), idlePct, fragPct);
	  }
	else
	  {
	    std::fprintf (fp,
			  "\"sectors_reserved\": null, \"pages_allocated\": %lld,"
			  " \"owner_switches\": %ld, \"unknown_sectors\": null,"
			  " \"unverified_owner_sectors\": %ld, \"tde_pages_probed\": %ld,"
			  " \"idle_pages\": null, \"idle_pct\": null, \"fragmentation_pct\": null,",
			  static_cast<long long> (alloc), switches, unverifiedOwners, vol.tdePages ());
	  }
	std::fprintf (fp,
		      " \"media_rotational\": %d,"
		      " \"buffered_pages\": %ld, \"unflushed_pages\": %ld, \"flushing_pages\": %ld, \"buffered_freed_pages\": %ld}%s\n",
		      DiskIoMonitor::mediaRotational (vol.path ().c_str ()),
		      bufmap_.isLoaded () ? bm.total : -1L, bufmap_.isLoaded () ? bm.dirty : -1L,
		      bufmap_.isLoaded () ? bm.flushing : -1L, bufmap_.isLoaded () ? bm.freed : -1L,
		      (nvolPrinted < nvolSelected - 1) ? "," : "");
	nvolPrinted++;
      }
    std::fprintf (fp, "  ],\n");

    if (bufmap_.isLoaded ())
      {
	std::fprintf (fp,
		      "  \"bufmap\": {\"snapshot_epoch\": %lld, \"num_buffers\": %ld, \"resident\": %ld, \"unflushed_pages\": %ld,"
		      " \"log_append_lsa\": \"%s\", \"log_flushed_lsa\": \"%s\", \"log_eof_lsa\": \"%s\", \"oldest_dirty_lsa\": \"%s\"},\n",
		      static_cast<long long> (bufmap_.timestamp ()), bufmap_.numBuffers (), bufmap_.numRecords (),
		      bufmap_.numDirty (), LsaUtil::toString (bufmap_.logAppendLsa ()).c_str (),
		      LsaUtil::toString (bufmap_.logFlushedLsa ()).c_str (),
		      LsaUtil::toString (bufmap_.logEofLsa ()).c_str (),
		      LsaUtil::toString (bufmap_.oldestDirtyLsa ()).c_str ());
      }

    /* Files */
    std::fprintf (fp, "  \"files\": [\n");
    int printedFiles = 0;
    for (int fi = 0; fi < files_.count (); fi++)
      {
	FileEntry &f = files_[fi];
	if (f.isTombstone ())
	  {
	    continue;
	  }
	std::string name;
	std::string iname;
	if (!OID_ISNULL (&f.classOid))
	  {
	    name = inspector_.resolveClassName (f);
	    if (f.ftype == FILE_BTREE || f.ftype == FILE_BTREE_OVERFLOW_KEY)
	      {
		iname = inspector_.resolveIndexName (f);
	      }
	  }
	const Volume *fv = vols_.findByVolId (f.vfid.volid);
	const bool isTempFile = (f.ftype == FILE_TEMP || f.ftype == FILE_QUERY_AREA || (fv != nullptr && fv->isTempPurpose ()));
	std::fprintf (fp,
		      "%s    {\"vfid\": \"%d|%d\", \"type\": \"%s\", \"class\": \"%s\", \"index\": \"%s\","
		      " \"pages_total\": %d, \"pages_user\": %d, \"pages_free\": %d, \"pages_ftab\": %d,"
		      " \"sectors\": %d, \"alloc_pages\": %lld, \"tracked\": %s}",
		      printedFiles++ ? ",\n" : "",
		      static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid),
		      FileTypeInfo::fileTypeName (f.ftype),
		      FormatUtil::jsonEscape (name).c_str (), FormatUtil::jsonEscape (iname).c_str (),
		      f.nPageTotal, f.nPageUser, f.nPageFree, f.nPageFtab, f.nSectorTotal,
		      static_cast<long long> (f.allocPages),
		      (discovery_.trackerState () != 1 || isTempFile) ? "null"
		      : f.tracked == 1 ? "true"
		      : f.tracked == 2 ? "\"deleted\"" : "false");
      }
    std::fprintf (fp, "%s  ],\n", printedFiles ? "\n" : "");

    /* By kind */
    static const char *const kNames[5] = {"data", "index", "catalog", "system", "temp"};
    int64_t kp[5] = {0, 0, 0, 0, 0};
    long kf[5] = {0, 0, 0, 0, 0};
    for (int fi = 0; fi < files_.count (); fi++)
      {
	if (files_[fi].nSectorTotal == 0 && files_[fi].sectorsSeen == 0)
	  {
	    continue;
	  }
	const int ki = FileTypeInfo::kindIndex (files_[fi].ftype);
	if (ki >= 0 && ki < 5)
	  {
	    kp[ki] += files_[fi].allocPages;
	    kf[ki]++;
	  }
      }
    std::fprintf (fp, "  \"by_kind\": {");
    for (int k = 0; k < 5; k++)
      {
	std::fprintf (fp, "%s\"%s\": {\"files\": %ld, \"pages\": %lld}",
		      k ? ", " : "", kNames[k], kf[k], static_cast<long long> (kp[k]));
      }
    std::fprintf (fp, "},\n");

    /* Compaction priority */
    std::fprintf (fp, "  \"compaction_priority\": [\n");
    int printed = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	if (!opts_.volFilter.isSelected (vols_.at (vi).volId ()) || vols_.at (vi).isTempPurpose ())
	  {
	    continue;
	  }
	const auto frags = FragmentationAnalyzer::analyzeVolume (vols_.at (vi), files_);
	for (size_t t = 0; t < frags.size () && t < static_cast<size_t> (FragmentationAnalyzer::kTopN); t++)
	  {
	    if (frags[t].extents <= 1)
	      {
		break;
	      }
	    const std::string lab = inspector_.fileLabel (frags[t].fileIdx);
	    const std::string plab = (frags[t].peerIdx >= 0) ? inspector_.fileLabel (frags[t].peerIdx) : "";
	    std::fprintf (fp,
			  "%s    {\"volid\": %d, \"object\": \"%s\", \"type\": \"%s\","
			  " \"sectors\": %ld, \"extents\": %ld, \"extents_per_1k_sectors\": %.1f,"
			  " \"ideal_sequential_reads\": %ld, \"actual_extent_starts\": %ld,"
			  " \"interleaved_with\": \"%s\", \"boundaries\": %ld}",
			  printed ? ",\n" : "", frags[t].volid, FormatUtil::jsonEscape (lab).c_str (),
			  FileTypeInfo::fileTypeName (files_[frags[t].fileIdx].ftype),
			  frags[t].sectors, frags[t].extents, frags[t].density * 1000.0,
			  FragmentationAnalyzer::idealSequentialReads (frags[t].sectors), frags[t].extents,
			  FormatUtil::jsonEscape (plab).c_str (), frags[t].peerBoundaries);
	    printed++;
	  }
      }
    std::fprintf (fp, "%s  ],\n", printed ? "\n" : "");

    /* Skipped volumes */
    std::fprintf (fp, "  \"skipped_volumes\": [");
    int sn = 0;
    for (const auto &sk : vols_.skipped ())
      {
	if (!opts_.volFilter.isSelected (sk.listedVolId))
	  {
	    continue;
	  }
	std::fprintf (fp, "%s\n    {\"listed_volid\": %d, \"path\": \"%s\", \"damaged\": %s, \"cause\": \"%s\", \"reason\": \"%s\"}",
		      sn++ ? "," : "", sk.listedVolId, FormatUtil::jsonEscape (sk.path).c_str (),
		      sk.cause == SkipCause::Damaged ? "true" : "false", sk.causeName (),
		      FormatUtil::jsonEscape (sk.reason).c_str ());
      }
    std::fprintf (fp, "%s],\n", sn ? "\n  " : "");

    /* Findings & Notes (unbounded, zero truncation risk!) */
    DiagnosticReport report = DiagnosticsEngine::evaluate (opts_, vols_, files_, bufmap_, inspector_,
							 discovery_.sweepLeft (), discovery_.dupSectorClaims (),
							 discovery_.firstDupVol (), discovery_.firstDupSect ());
    std::fprintf (fp, "  \"findings\": [\n");
    for (size_t i = 0; i < report.findings.size (); i++)
      {
	std::fprintf (fp, "%s    %s", i ? ",\n" : "", report.findings[i].jsonBody.c_str ());
      }
    std::fprintf (fp, "%s  ],\n", report.findings.empty () ? "" : "\n");

    std::fprintf (fp, "  \"notes\": [");
    if (!report.notes.empty ())
      {
	std::fprintf (fp, "\n");
	for (size_t i = 0; i < report.notes.size (); i++)
	  {
	    std::fprintf (fp, "%s    %s", i ? ",\n" : "", report.notes[i].jsonBody.c_str ());
	  }
	std::fprintf (fp, "\n  ");
      }
    std::fprintf (fp, "]\n}\n");
    return report;
  }
} // namespace cub_volmap
