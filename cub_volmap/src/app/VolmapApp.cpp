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

#include "app/VolmapApp.hpp"
#include "core/Options.hpp"
#include "analysis/DiagnosticsEngine.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "render/BatchReporter.hpp"
#include "render/JsonReporter.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/DeepScanner.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
#include "tui/InteractiveViewer.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    struct FileCloser
    {
      void operator() (FILE *fp) const noexcept
      {
	if (fp != nullptr && fp != stdout)
	  {
	    std::fclose (fp);
	  }
      }
    };
  } // namespace

  int VolmapApp::run (int argc, char **argv)
  {
    Options opts;
    const ParseStatus ps = OptionParser::parse (argc, argv, opts);
    if (ps == ParseStatus::Help)
      {
	OptionParser::printUsage (argv[0]);
	return EXIT_SUCCESS;
      }
    if (ps == ParseStatus::Version)
      {
	OptionParser::printVersion ();
	return EXIT_SUCCESS;
      }
    if (ps == ParseStatus::Error)
      {
	return EXIT_FAILURE;
      }
    if (opts.interactive && (!isatty (0) || !isatty (fileno (stdout))))
      {
	std::fprintf (stderr, "volmap: -i requires a terminal on stdin and stdout\n");
	return EXIT_FAILURE;
      }

    /* 1. Resolve & open volumes. */
    VolumeRepository vols;
    if (!vols.resolveAndOpen (opts))
      {
	vols.warnIfUnsupported (opts.volFilter);
	return EXIT_FAILURE;
      }
    if (!vols.dbName ().empty ())
      {
	opts.dbName = vols.dbName ();
      }

    /* Verify every volume id requested via -V exists (prevents silent exit 0 on typos). */
    if (!vols.validateRequestedVolumes (opts.volFilter))
      {
	vols.warnIfUnsupported (opts.volFilter);
	return EXIT_FAILURE;
      }

    if (opts.interactive)
      {
	bool hasSelectedVol = false;
	for (int vi = 0; vi < vols.count (); vi++)
	  {
	    if (opts.volFilter.isSelected (vols.at (vi).volId ()))
	      {
		hasSelectedVol = true;
		break;
	      }
	  }
	if (!hasSelectedVol)
	  {
	    std::fprintf (stderr, "%s\n",
			  (vols.count () == 0) ? "volmap: no volume could be opened - nothing to browse"
					       : "volmap: no selected volume could be opened - nothing to browse");
	    vols.warnIfUnsupported (opts.volFilter);
	    return 3;
	  }
      }

    /* 2. Environment monitors (/proc only). */
    ProcessMonitor proc;
    proc.scan (opts.dbName, vols.vinfPath (), vols.logInfo ().release, vols.activeLogPath ());

    DiskIoMonitor io;
    if (vols.count () > 0)
      {
	int ioVi = 0;
	for (int vi = 0; vi < vols.count (); vi++)
	  {
	    if (opts.volFilter.isSelected (vols.at (vi).volId ()))
	      {
		ioVi = vi;
		break;
	      }
	  }
	io.begin (vols.at (ioVi).path (), proc.snapshot ().serverPid);
      }

    /* 3. File discovery (tracker + probe, or progressive for -i). */
    FileRegistry files;
    files.setQuiet (opts.interactive);
    FileDiscovery discovery (vols, files, opts.noTracker, opts.fullSweep);
    if (opts.interactive)
      {
	discovery.beginProgressive ();
      }
    else
      {
	if (!discovery.discoverAll ())
	  {
	    return EXIT_FAILURE;
	  }
	if (discovery.sweepLeft () > 0)
	  {
	    std::fprintf (stderr,
			  "volmap: %ld reserved sectors still have no owner after the first pass - more than %d,"
			  " so their pages were not probed; --full-sweep probes them\n",
			  discovery.sweepLeft (), kAutoSweepMax);
	  }
      }

    /* 4. Optional OS page-cache residency (-m) in batch text mode. */
    if (opts.residency && !opts.interactive)
      {
	if (opts.json)
	  {
	    std::fprintf (stderr, "volmap: -m/--residency skipped (--format=json does not emit residency metrics)\n");
	  }
	else
	  {
	    for (int vi = 0; vi < vols.count (); vi++)
	      {
		if (opts.volFilter.isSelected (vols.at (vi).volId ()))
		  {
		    (void) vols.at (vi).readResidency ();
		  }
	      }
	  }
      }

    /* 5. Optional buffer-pool snapshot (--bufmap). */
    BufferPoolSnapshot bufmap;
    if (!opts.bufmapPath.empty ())
      {
	bufmap.configure (opts.bufmapPath, opts.dbName);
	if (!bufmap.load (vols) && !opts.interactive)
	  {
	    std::fprintf (stderr, "volmap: %s\n", bufmap.summary ().c_str ());
	  }
      }

    /* 6. Optional refresh loop hook (VOLMAP_REFRESH_LOOPS). */
    if (!opts.interactive && std::getenv ("VOLMAP_REFRESH_LOOPS") != nullptr)
      {
	const int loops = std::atoi (std::getenv ("VOLMAP_REFRESH_LOOPS"));
	const char *rs = std::getenv ("VOLMAP_REFRESH_SLEEP");
	if (rs != nullptr && std::atoi (rs) > 0)
	  {
	    sleep (static_cast<unsigned> (std::atoi (rs)));
	  }
	for (int li = 0; li < loops; li++)
	  {
	    (void) discovery.refresh ();
	    std::fprintf (stderr, "refresh %d: %ld files from cache, %ld re-walked, tracker %s\n",
			  li + 1, discovery.lastRefreshCached (), discovery.lastRefreshWalked (),
			  discovery.lastRefreshTrackerWalked () ? "re-walked" : "unchanged, skipped");
	  }
      }

    /* 7. Optional L4 deep scan (--deep) in batch text mode. */
    if (opts.deep && !opts.interactive)
      {
	if (opts.json)
	  {
	    std::fprintf (stderr, "volmap: --deep scan skipped (--format=json does not emit deep scan metrics)\n");
	  }
	else
	  {
	    std::string hr;
	    if (proc.holdReason (hr))
	      {
		std::fprintf (stderr, "volmap: --deep scan skipped (%s)\n", hr.c_str ());
	      }
	    else
	      {
		if (!DeepScanner::verifyMincoreTrust (vols, opts.volFilter))
		  {
		    return EXIT_FAILURE;
		  }
		DeepScanner::scan (vols, opts.volFilter);
	      }
	  }
      }

    /* 8. Open output file (deferred until DB open & discovery succeed) and emit presentation. */
    std::unique_ptr<FILE, FileCloser> outGuard;
    FILE *outfp = stdout;
    if (!opts.interactive && !opts.outputFile.empty ())
      {
	outfp = std::fopen (opts.outputFile.c_str (), "w");
	if (outfp == nullptr)
	  {
	    std::fprintf (stderr, "volmap: cannot open output file %s\n", opts.outputFile.c_str ());
	    return EXIT_FAILURE;
	  }
	outGuard.reset (outfp);
      }

    RecordInspector inspector (vols, files);
    DiagnosticReport diag;
    if (opts.interactive)
      {
	InteractiveViewer viewer (opts, vols, files, discovery, bufmap, proc, io, inspector);
	if (!viewer.run ())
	  {
	    return EXIT_FAILURE;
	  }
      }
    else
      {
	std::unique_ptr<Reporter> reporter;
	if (opts.json)
	  {
	    reporter = std::make_unique<JsonReporter> (opts, vols, files, discovery, bufmap, proc, io, inspector);
	  }
	else
	  {
	    reporter = std::make_unique<BatchReporter> (opts, vols, files, discovery, bufmap, proc, io, inspector);
	  }
	diag = reporter->emit (outfp);
	bool writeErr = (std::ferror (outfp) != 0);
	if (std::fflush (outfp) != 0)
	  {
	    writeErr = true;
	  }
	if (outGuard)
	  {
	    FILE *fp = outGuard.release ();
	    if (std::fclose (fp) != 0)
	      {
		writeErr = true;
	      }
	  }
	if (writeErr)
	  {
	    std::fprintf (stderr, "volmap: error writing output%s%s\n",
			  opts.outputFile.empty () ? "" : " to ",
			  opts.outputFile.empty () ? "" : opts.outputFile.c_str ());
	    return EXIT_FAILURE;
	  }
      }

    /* Compute exit code BEFORE RAII teardown (zero use-after-free risk!). */
    const bool exitCheck = diag.shouldExit2 (opts);
    const bool hasIncomplete = (vols.skippedSelectedCount (opts.volFilter) > 0)
			       || vols.hasUnsupportedSelected (opts.volFilter);

    vols.warnIfUnsupported (opts.volFilter);
    return exitCheck ? 2 : (hasIncomplete ? 3 : EXIT_SUCCESS);
  }
} // namespace cub_volmap
