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

#include "render/BatchReporter.hpp"
#include "core/FormatUtil.hpp"
#include "render/CellModel.hpp"

#include <ctime>

namespace cub_volmap
{
  BatchReporter::BatchReporter (const Options &opts, VolumeRepository &vols, FileRegistry &files,
				const FileDiscovery &discovery, const BufferPoolSnapshot &bufmap,
				const ProcessMonitor &proc, DiskIoMonitor &io, RecordInspector &inspector)
    : opts_ (opts), vols_ (vols), files_ (files), discovery_ (discovery), bufmap_ (bufmap),
      proc_ (proc), io_ (io), inspector_ (inspector)
  {
  }

  void BatchReporter::printShutdown (FILE *fp) const
  {
    const auto &lg = vols_.logInfo ();
    if (lg.shutdownState == 1)
      {
	std::fprintf (fp, "  log: release %s, shut down cleanly\n", lg.release.c_str ());
      }
    else if (lg.shutdownState == 0)
      {
	std::fprintf (fp,
		      "  log: release %s, NOT shut down cleanly - the server is running, or it stopped without a clean"
		      " shutdown and restart recovery has not run: volumes may lack changes that are only in the log, and"
		      " may hold torn pages that restart replaces from the double write buffer\n",
		      lg.release.c_str ());
      }
    else if (vols_.vinfPath ().empty () && !lg.found)
      {
	std::fprintf (fp, "  log: unavailable (no vinf, no _lgat)\n");
      }
    else
      {
	std::fprintf (fp, "  log: %s - shutdown state unknown\n",
		      !lg.release.empty () ? "header fields not recognised" : "active log not found or unreadable");
      }
  }

  void BatchReporter::printEnvironment (FILE *fp) const
  {
    const std::string st = proc_.serverStateDescription (vols_.logInfo ().shutdownState);
    std::fprintf (fp, "  server: %s\n", st.c_str ());
    const auto &ps = proc_.snapshot ();
    if (!ps.util.empty ())
      {
	char el[32] = "";
	if (ps.utilElapsed >= 0)
	  {
	    std::snprintf (el, sizeof (el), ", %lds", ps.utilElapsed);
	  }
	std::fprintf (fp,
		      "  maintenance: cubrid %s is running on this database (pid %ld%s) - the map is the disk as that run"
		      " leaves it\n",
		      ps.util.c_str (), static_cast<long> (ps.utilPid), el);
      }
    if (io_.hasSample ())
      {
	std::fprintf (fp, "  disk: %s busy %.0f%% during this run, %.1f MB/s%s",
		      io_.deviceName ().c_str (), io_.utilPct (), io_.mbPerSec (),
		      io_.isBusy () ? " (busy: another load is using it)" : "");
	if (io_.hasServerIo ())
	  {
	    std::fprintf (fp, "; cub_server %.1f MB/s", io_.serverMbPerSec ());
	  }
	std::fprintf (fp, "\n");
      }
    else if (io_.hasServerIo ())
      {
	std::fprintf (fp, "  disk: unavailable; cub_server %.1f MB/s\n", io_.serverMbPerSec ());
      }
  }

  void BatchReporter::printDiscovery (FILE *fp) const
  {
    int untracked = 0, deleted = 0;
    for (int k = 0; k < files_.count (); k++)
      {
	const FileEntry &f = files_[k];
	if (f.isTombstone ())
	  {
	    continue;
	  }
	const Volume *fv = vols_.findByVolId (f.vfid.volid);
	const bool isTempFile = (f.ftype == FILE_TEMP || f.ftype == FILE_QUERY_AREA || (fv != nullptr && fv->isTempPurpose ()));
	if (!isTempFile && f.tracked == 0)
	  {
	    untracked++;
	  }
	if (f.tracked == 2)
	  {
	    deleted++;
	  }
      }
    if (discovery_.trackerState () == 1)
      {
	std::fprintf (fp, "  files: %d listed in the file tracker", discovery_.filesTracked ());
	if (deleted > 0)
	  {
	    std::fprintf (fp, " (%d marked deleted, sectors freed by vacuum later)", deleted);
	  }
	std::fprintf (fp, "; %ld sector%s probed for the rest", discovery_.probeSectors (),
		      discovery_.probeSectors () == 1 ? "" : "s");
	if (untracked > 0)
	  {
	    std::fprintf (fp, ", %d file%s found that the tracker does not list", untracked,
			  untracked == 1 ? "" : "s");
	  }
	std::fprintf (fp, "\n");
      }
    else if (discovery_.trackerState () == -1)
      {
	std::fprintf (fp, "  files: file tracker not read (%s) - found by probing the first page of %ld reserved sectors\n",
		      discovery_.trackerWhy ().c_str (), discovery_.probeSectors ());
      }
    else if (discovery_.noTracker ())
      {
	std::fprintf (fp, "  files: found by probing the first page of %ld reserved sectors (--no-tracker)\n",
		      discovery_.probeSectors ());
      }
  }

  void BatchReporter::printSkipped (FILE *fp) const
  {
    const int n = vols_.skippedSelectedCount (opts_.volFilter);
    if (n == 0)
      {
	return;
      }
    std::fprintf (fp, "%sSKIPPED VOLUMES%s  %d skipped, not shown\n",
		  opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset, n);
    for (const auto &sk : vols_.skipped ())
      {
	if (!opts_.volFilter.isSelected (sk.listedVolId))
	  {
	    continue;
	  }
	std::fprintf (fp, "  [vol %d] %s: %s%s\n", sk.listedVolId, sk.path.c_str (), sk.reason.c_str (),
		      sk.cause == SkipCause::Damaged ? " (damaged header)" : "");
      }
    std::fprintf (fp, "\n");
  }

  void BatchReporter::printFindings (FILE *fp, const DiagnosticReport &report) const
  {
    std::fprintf (fp, "%sFINDINGS%s\n", opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset);
    for (const auto &f : report.findings)
      {
	std::fprintf (fp, "  %s\n", f.humanLine.c_str ());
      }
    for (const auto &n : report.notes)
      {
	std::fprintf (fp, "  note: %s\n", n.humanLine.c_str ());
      }
    if (report.findings.empty ())
      {
	bool hasSweepSkipped = false;
	for (const auto &n : report.notes)
	  {
	    if (n.kind == "sweep_skipped")
	      {
		hasSweepSkipped = true;
		break;
	      }
	  }
	std::fprintf (fp, "%s\n",
		      vols_.hasUnsupportedSelected (opts_.volFilter)
			? "  no findings (unsupported volume version - integrity checks skipped)"
			: (hasSweepSkipped ? "  no findings (some sectors were not probed; rerun with --full-sweep)"
					   : "  no findings - ownership fully attributed, no skew"));
      }
    std::fprintf (fp, "\n");
  }

  DiagnosticReport BatchReporter::emit (FILE *fp)
  {
    int64_t totalBytes = 0, totalReservedPages = 0, totalAllocPages = 0;
    int untrustedStabVols = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	totalBytes += static_cast<int64_t> (v.nSectTotal ()) * kSectNPages * v.ioPageSize ();
	if (v.stabOutOfRange ())
	  {
	    untrustedStabVols++;
	  }
      }
    if (untrustedStabVols == 0)
      {
	for (int i = 0; i < files_.count (); i++)
	  {
	    totalReservedPages += static_cast<int64_t> (files_[i].nSectorTotal) * kSectNPages;
	    totalAllocPages += files_[i].allocPages;
	  }
      }
    else
      {
	for (int i = 0; i < files_.count (); i++)
	  {
	    for (const auto &sr : files_[i].sects)
	      {
		const Volume *sv = vols_.findByVolId (sr.volid);
		if (sv != nullptr && !sv->stabOutOfRange ())
		  {
		    totalReservedPages += kSectNPages;
		    totalAllocPages += __builtin_popcountll (sr.bitmap);
		  }
	      }
	  }
      }

    const time_t now = std::time (nullptr);
    struct tm tmv;
    char ts[32] = "";
    if (localtime_r (&now, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%Y-%m-%d %H:%M:%S", &tmv);
      }

    std::fprintf (fp, "\n%sCUBRID VOLUME MAP%s  db %s  %s  volumes %d, files %d, total %s\n",
		  opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset,
		  opts_.dbName.empty () ? "?" : opts_.dbName.c_str (), ts,
		  vols_.count (), files_.activeCount (), FormatUtil::humanBytes (totalBytes).c_str ());

    printShutdown (fp);
    if (vols_.hasUnsupportedSelected (opts_.volFilter))
      {
	std::fprintf (fp, "  warning: %s\n", vols_.unsupportedBannerSelected (opts_.volFilter).c_str ());
      }
    for (const auto &cn : vols_.chainNotes ())
      {
	std::fprintf (fp, "  %s\n", cn.c_str ());
      }
    io_.finishBatchWindow (proc_.snapshot ().serverPid);
    printEnvironment (fp);
    printDiscovery (fp);

    if (untrustedStabVols > 0 && untrustedStabVols == vols_.count ())
      {
	int64_t allVolAlloc = 0;
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    const Volume &v = vols_.at (vi);
	    const auto &vr = v.read ();
	    for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	      {
		allVolAlloc += vr.alloc[static_cast<size_t> (s)];
	      }
	  }
	std::fprintf (fp, "  pages unknown reserved / %lld allocated  (sector table untrusted on all %d volume(s))\n",
		      static_cast<long long> (allVolAlloc), untrustedStabVols);
      }
    else if (totalReservedPages > 0)
      {
	const int64_t idlep = (totalReservedPages - totalAllocPages > 0) ? (totalReservedPages - totalAllocPages) : 0;
	const int psz = (vols_.count () > 0) ? vols_.at (0).ioPageSize () : 16384;
	const double ip = 100.0 * static_cast<double> (idlep) / static_cast<double> (totalReservedPages);
	char exclNote[80] = "";
	if (untrustedStabVols > 0)
	  {
	    std::snprintf (exclNote, sizeof (exclNote), "  [excludes %d volume(s) with untrusted sector table]",
			   untrustedStabVols);
	  }
	std::fprintf (fp, "  pages %lld reserved / %lld allocated  (idle %s = %.2f%%)%s%s\n",
		      static_cast<long long> (totalReservedPages), static_cast<long long> (totalAllocPages),
		      FormatUtil::humanBytes (idlep * psz).c_str (), ip,
		      (ip >= 50.0) ? "  [high idle is normal on small databases: files round up to 1MB sectors]" : "",
		      exclNote);
      }
    std::fprintf (fp, "\n");

    /* Legend */
    if (opts_.plain)
      {
	std::fprintf (fp,
		      "LEGEND  data @ 0 8   index / \\ X   catalog + = *   system $   temp ~\n"
		      "        (same kind cycles its family per FILE - a character change inside one family = file boundary)\n"
		      "        _ reserved-empty   . unreserved   # volume metadata   ? unknown owner\n\n");
      }
    else
      {
	std::fprintf (fp,
		      "%sLEGEND%s  ALLOCATION ramp per kind (glyph = pages allocated in the cell, not record density):\n"
		      "          \033[34mdata (34\033[0m/\033[36m36\033[0m) / \033[32mindex (32\033[0m/\033[35m35\033[0m) / \033[31mcat+sys (31/91)\033[0m / \033[38;5;215moos/ovf (215\033[0m/\033[38;5;172m172)\033[0m : braille \xe2\xa0\xbf 100%%  \xe2\xa0\xbe 80%%  \xe2\xa0\xb6 60%%  \xe2\xa0\xb4 40%%  \xe2\xa0\xa4 <=20%%\n"
		      "          temp    braille ramp, per-file color\n"
		      "        tone flips at every file change: \033[34mconstant\033[0m=contiguous file, \033[34mfl\033[36mip\033[34mpi\033[36mng\033[0m=interleaved files\n"
		      "        \033[38;5;208m\xe2\xa0\x82\033[0m resv (reserved-empty)   \033[38;5;242m\xe2\xa0\x82\033[0m unreserved   "
		      "\033[38;5;238m#\033[0m volume metadata   ? unknown owner\n"
		      "        owner switches = tone-flip count = fragmentation metric   "
		      "idle = reserved - allocated pages (space reserved but not yet written)\n\n",
		      ansi::kBold, ansi::kReset);
      }

    if (bufmap_.hasPath ())
      {
	const std::string bsum = bufmap_.summary ();
	if (opts_.plain)
	  {
	    std::fprintf (fp,
			  "BUFMAP  %s\n        (per-volume 'buf N pages (unflushed M)' = pages of that volume in cub_server's buffer pool; unflushed = DIRTY or FLUSHING)\n\n",
			  bsum.c_str ());
	  }
	else
	  {
	    std::fprintf (fp,
			  "%sBUFMAP%s  %s\n        background \033[48;5;23m teal \033[49m = cell has buffered pages   "
			  "\033[48;5;53m purple \033[49m = cell has unflushed buffered pages, DIRTY or FLUSHING (memory newer than volume)\n\n",
			  ansi::kBold, ansi::kReset, bsum.c_str ());
	  }
      }

    const HighlightState emptyHl;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (!opts_.volFilter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	const auto &r = vol.read ();
	long res = 0, switches = 0, unknown2 = 0, unverifiedOwners = 0;
	int64_t alloc = 0;
	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    const size_t sid = static_cast<size_t> (s);
	    res += r.stab[sid];
	    alloc += r.alloc[sid];
	    if (r.stab[sid] && r.owner[sid] < 0 && !vol.isSystemSector (s))
	      {
		unknown2++;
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

	const long totalPages = vol.totalPages ();
	long cells = static_cast<long> (opts_.width) * opts_.rows;
	long perPages = opts_.full
			  ? 1
			  : (((totalPages + cells - 1) / cells + kSectNPages - 1) / kSectNPages) * kSectNPages;
	if (perPages < 1)
	  {
	    perPages = 1;
	  }
	if (opts_.full)
	  {
	    cells = totalPages;
	  }

	/* Count map-visible switches. */
	long visibleSwitches = 0;
	{
	  int pm = -1, dpm = -1, dtn = 0;
	  for (long c2 = 0; c2 < cells; c2++)
	    {
	      const MapCell cl = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, false, emptyHl,
							 c2 * perPages, perPages, totalPages, dpm, dtn, false);
	      if (cl.state == ' ')
		{
		  break;
		}
	      if (cl.maj >= 0)
		{
		  if (pm >= 0 && cl.maj != pm)
		    {
		      visibleSwitches++;
		    }
		  pm = cl.maj;
		}
	    }
	}

	std::string resinfo;
	if (vol.hasOosStorageFormat ())
	  {
	    char fb[32];
	    std::snprintf (fb, sizeof (fb), "  fmt %d(OOS)", static_cast<int> (vol.storageFormat ()));
	    resinfo += fb;
	  }
	if (opts_.residency && vol.residency ().available ())
	  {
	    const int sub = vol.ioPageSize () / 4096;
	    char rb[64];
	    std::snprintf (rb, sizeof (rb), "  resident %.1f%%",
			   totalPages > 0 ? 100.0 * static_cast<double> (vol.residency ().resTotal)
					      / (static_cast<double> (totalPages) * sub)
					  : 0.0);
	    resinfo += rb;
	  }
	else if (opts_.residency && vol.residency ().untrusted)
	  {
	    resinfo += "  resident unknown (needs file owner or write permission)";
	  }
	if (bufmap_.isEnabled () && bufmap_.isLoaded () && vol.bufmap ().available ())
	  {
	    const auto &bm = vol.bufmap ();
	    char bb[128], fl[40] = "", fr[40] = "";
	    if (bm.flushing > 0)
	      {
		std::snprintf (fl, sizeof (fl), ", flushing %ld", bm.flushing);
	      }
	    if (bm.freed > 0)
	      {
		std::snprintf (fr, sizeof (fr), ", freed %ld", bm.freed);
	      }
	    std::snprintf (bb, sizeof (bb), "  buf %ld pages (unflushed %ld%s%s)", bm.total, bm.dirty, fl, fr);
	    resinfo += bb;
	  }

	if (vol.stabOutOfRange ())
	  {
	    std::fprintf (fp, "%s[%3d] %s  sectors unknown/%d reserved (stab untrusted)  (cell = %ld pages = %s)%s%s\n",
			  opts_.plain ? "" : ansi::kBold, static_cast<int> (vol.volId ()),
			  FormatUtil::humanBytes (static_cast<int64_t> (totalPages) * vol.ioPageSize ()).c_str (),
			  vol.nSectTotal (), perPages,
			  FormatUtil::humanBytes (static_cast<int64_t> (perPages) * vol.ioPageSize ()).c_str (),
			  resinfo.c_str (), opts_.plain ? "" : ansi::kReset);

	    char mapinfo[40] = "";
	    if (switches > visibleSwitches)
	      {
		std::snprintf (mapinfo, sizeof (mapinfo), " (map shows %ld)", visibleSwitches);
	      }
	    char uvinfo[40] = "";
	    if (unverifiedOwners > 0)
	      {
		std::snprintf (uvinfo, sizeof (uvinfo), ", unverified %ld", unverifiedOwners);
	      }
	    std::fprintf (fp,
			  "%spages unknown reserved / %lld allocated (idle unknown)  owner switches %ld%s  unknown n/a%s%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (alloc), switches, mapinfo, uvinfo,
			  opts_.plain ? "" : ansi::kReset);
	  }
	else
	  {
	    std::fprintf (fp, "%s[%3d] %s  sectors %ld/%d reserved (x64 = %lld pages)  (cell = %ld pages = %s)%s%s\n",
			  opts_.plain ? "" : ansi::kBold, static_cast<int> (vol.volId ()),
			  FormatUtil::humanBytes (static_cast<int64_t> (totalPages) * vol.ioPageSize ()).c_str (),
			  res, vol.nSectTotal (), static_cast<long long> (res) * kSectNPages, perPages,
			  FormatUtil::humanBytes (static_cast<int64_t> (perPages) * vol.ioPageSize ()).c_str (),
			  resinfo.c_str (), opts_.plain ? "" : ansi::kReset);

	    const int64_t idlep = static_cast<int64_t> (res) * kSectNPages - alloc;
	    char mapinfo[40] = "";
	    if (switches > visibleSwitches)
	      {
		std::snprintf (mapinfo, sizeof (mapinfo), " (map shows %ld)", visibleSwitches);
	      }
	    char uvinfo[40] = "";
	    if (unverifiedOwners > 0)
	      {
		std::snprintf (uvinfo, sizeof (uvinfo), ", unverified %ld", unverifiedOwners);
	      }
	    std::fprintf (fp, "%spages %lld reserved / %lld allocated (idle %s)  owner switches %ld%s  unknown %ld%s%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (res) * kSectNPages,
			  static_cast<long long> (alloc),
			  FormatUtil::humanBytes ((idlep > 0 ? idlep : 0) * vol.ioPageSize ()).c_str (),
			  switches, mapinfo, unknown2, uvinfo, opts_.plain ? "" : ansi::kReset);
	  }

	if (switches > 100 && visibleSwitches * 10 < switches)
	  {
	    std::fprintf (fp,
			  "%s  fragmentation detail mostly hidden by cell zoom - use -f or --check for per-page view%s\n",
			  opts_.plain ? "" : ansi::kDim, opts_.plain ? "" : ansi::kReset);
	  }

	const auto &ds = vol.deep ();
	if (opts_.deep && ds.dataPages == 0 && ds.tdeSkipped > 0)
	  {
	    std::fprintf (fp, "%sdeep: no readable data pages - %lld TDE pages excluded (not decrypted)%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (ds.tdeSkipped),
			  opts_.plain ? "" : ansi::kReset);
	  }
	if (opts_.deep && ds.dataPages > 0)
	  {
	    char tde[64] = "";
	    if (ds.tdeSkipped > 0)
	      {
		std::snprintf (tde, sizeof (tde), ", %lld TDE pages excluded (not decrypted)",
			       static_cast<long long> (ds.tdeSkipped));
	      }
	    std::fprintf (fp,
			  "%sdeep: data pages %lld, records %lld, in-page free %s of %s, forwarding %.2f%%%s"
			  "  (page cache returned %s, kept %s pre-warm)%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (ds.dataPages),
			  static_cast<long long> (ds.recs),
			  FormatUtil::humanBytes (ds.freeBytes).c_str (),
			  FormatUtil::humanBytes (ds.dataPages * vol.userSize ()).c_str (),
			  ds.slots > 0 ? 100.0 * static_cast<double> (ds.fwdSlots) / static_cast<double> (ds.slots) : 0.0,
			  tde, FormatUtil::humanBytes (ds.cacheReturned).c_str (),
			  FormatUtil::humanBytes (ds.cacheKept).c_str (), opts_.plain ? "" : ansi::kReset);
	  }

	int prevMaj = -1, tone = 0;
	vol.updateHwm ();
	for (long c = 0; c < cells; c++)
	  {
	    const long p0 = c * perPages;
	    if (p0 >= totalPages)
	      {
		break;
	      }
	    if (c % opts_.width == 0)
	      {
		if (c > 0)
		  {
		    std::fprintf (fp, "%s\n", opts_.plain ? "" : ansi::kReset);
		  }
	      }
	    const MapCell cell = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, false, emptyHl,
							 p0, perPages, totalPages, prevMaj, tone, true);
	    char cbuf[kCellStrMax];
	    CellRenderer::paint (cell, files_, emptyHl, opts_.plain, kPaintBgReset, cbuf, sizeof (cbuf));
	    std::fputs (cbuf, fp);
	  }
	std::fprintf (fp, "%s\n\n", opts_.plain ? "" : ansi::kReset);
      }

    /* BY KIND summary */
    static const char *const kKinds[5] = {"DATA", "INDEX", "CATALOG", "SYSTEM", "ETC(temp)"};
    std::fprintf (fp, "%sBY KIND%s\n", opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset);
    const int psz = (vols_.count () > 0) ? vols_.at (0).ioPageSize () : 16384;
    for (int ki = 0; ki < 5; ki++)
      {
	int cnt = 0;
	int64_t resPages = 0, allocPages = 0;
	for (int i = 0; i < files_.count (); i++)
	  {
	    if (files_[i].nSectorTotal == 0 && files_[i].sectorsSeen == 0)
	      {
		continue;
	      }
	    if (FileTypeInfo::kindIndex (files_[i].ftype) == ki)
	      {
		cnt++;
		resPages += static_cast<int64_t> (files_[i].nSectorTotal) * kSectNPages;
		allocPages += files_[i].allocPages;
	      }
	  }
	if (cnt == 0)
	  {
	    continue;
	  }
	const int64_t idle = (resPages - allocPages > 0) ? (resPages - allocPages) : 0;
	std::fprintf (fp, "  %-9s files %5d  reserved %9s  allocated %9s  idle %8s (%5.1f%%)\n",
		      kKinds[ki], cnt, FormatUtil::humanBytes (resPages * psz).c_str (),
		      FormatUtil::humanBytes (allocPages * psz).c_str (),
		      FormatUtil::humanBytes (idle * psz).c_str (),
		      resPages > 0 ? (100.0 * static_cast<double> (idle) / static_cast<double> (resPages)) : 0.0);
      }
    std::fprintf (fp, "\n");

    printSkipped (fp);

    DiagnosticReport report;
    if (opts_.check || opts_.warnIdlePct > 0)
      {
	report = DiagnosticsEngine::evaluate (opts_, vols_, files_, bufmap_, inspector_, discovery_.sweepLeft (),
					      discovery_.dupSectorClaims (), discovery_.firstDupVol (),
					      discovery_.firstDupSect ());
	printFindings (fp, report);
      }
    return report;
  }
} // namespace cub_volmap
