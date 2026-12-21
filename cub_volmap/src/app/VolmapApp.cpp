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
#include "core/DatabaseConfig.hpp"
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

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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

    struct ProtectedFile
    {
      dev_t dev = 0;
      ino_t ino = 0;
      std::string path;
    };

    const ProtectedFile *findProtectedMatch (const struct stat &st, const std::vector<ProtectedFile> &prot) noexcept
    {
      for (const auto &pf : prot)
	{
	  if (pf.dev == st.st_dev && pf.ino == st.st_ino)
	    {
	      return &pf;
	    }
	}
      return nullptr;
    }

    FILE *openSafeOutputFile (const Options &opts, const VolumeRepository &vols)
    {
      std::vector<ProtectedFile> prot;
      auto addInode = [&prot] (dev_t dev, ino_t ino, const std::string &p) {
	if (ino != 0)
	  {
	    prot.push_back (ProtectedFile{dev, ino, p});
	  }
      };
      auto addPath = [&prot] (const std::string &p) {
	if (p.empty ())
	  {
	    return;
	  }
	struct stat st{};
	if (stat (p.c_str (), &st) == 0)
	  {
	    prot.push_back (ProtectedFile{st.st_dev, st.st_ino, p});
	  }
      };

      for (int vi = 0; vi < vols.count (); vi++)
	{
	  const Volume &v = vols.at (vi);
	  addInode (v.inodeDev (), v.inodeNum (), v.path ());
	  addPath (v.path ());
	}
      for (const auto &sk : vols.skipped ())
	{
	  addPath (sk.path);
	}
      addPath (vols.vinfPath ());
      if (!vols.vinfPath ().empty ())
	{
	  std::vector<VinfEntry> entries;
	  if (DatabaseConfig::readVinfEntries (vols.vinfPath (), entries, true))
	    {
	      for (const auto &e : entries)
		{
		  addPath (e.path);
		}
	    }
	}
      addPath (vols.activeLogPath ());
      if (!vols.baseDir ().empty () && !vols.dbName ().empty ())
	{
	  const std::string dirPrefix = (vols.baseDir () == "/") ? "/" : (vols.baseDir () + "/");
	  const std::string dbBase = dirPrefix + vols.dbName ();
	  addPath (dbBase + "_vinf");
	  addPath (dbBase + "_lginf");
	  addPath (dbBase + "_dwb");
	  addPath (dbBase + "_bkvinf");

	  const std::string lgarPrefix = vols.dbName () + "_lgar";
	  DIR *d = opendir (vols.baseDir ().c_str ());
	  if (d != nullptr)
	    {
	      struct dirent *de = nullptr;
	      while ((de = readdir (d)) != nullptr)
		{
		  if (std::strncmp (de->d_name, lgarPrefix.c_str (), lgarPrefix.size ()) == 0)
		    {
		      addPath (dirPrefix + de->d_name);
		    }
		}
	      closedir (d);
	    }
	}
      addPath (opts.dbArg);
      addPath (opts.bufmapPath);
      const char *envDbs = std::getenv ("CUBRID_DATABASES");
      if (envDbs != nullptr && envDbs[0] != '\0')
	{
	  addPath (std::string (envDbs) + "/databases.txt");
	}
      const char *envCub = std::getenv ("CUBRID");
      if (envCub != nullptr && envCub[0] != '\0')
	{
	  addPath (std::string (envCub) + "/databases/databases.txt");
	}

      struct stat preSt{};
      if (stat (opts.outputFile.c_str (), &preSt) == 0)
	{
	  const ProtectedFile *hit = findProtectedMatch (preSt, prot);
	  if (hit != nullptr)
	    {
	      std::fprintf (stderr, "volmap: refusing to overwrite input/database file '%s' (same file as '%s')\n",
			    opts.outputFile.c_str (), hit->path.c_str ());
	      return nullptr;
	    }
	}

      /* Open without O_TRUNC and re-verify (dev, ino) on the open fd before truncating. */
      const int fd = open (opts.outputFile.c_str (), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
      if (fd < 0)
	{
	  std::fprintf (stderr, "volmap: cannot open output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (errno));
	  return nullptr;
	}
      struct stat outSt{};
      if (fstat (fd, &outSt) != 0)
	{
	  const int err = errno;
	  close (fd);
	  std::fprintf (stderr, "volmap: cannot stat output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (err));
	  return nullptr;
	}
      const ProtectedFile *hit = findProtectedMatch (outSt, prot);
      if (hit != nullptr)
	{
	  close (fd);
	  std::fprintf (stderr, "volmap: refusing to overwrite input/database file '%s' (same file as '%s')\n",
			opts.outputFile.c_str (), hit->path.c_str ());
	  return nullptr;
	}
      if (S_ISREG (outSt.st_mode) && ftruncate (fd, 0) != 0)
	{
	  const int err = errno;
	  close (fd);
	  std::fprintf (stderr, "volmap: cannot truncate output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (err));
	  return nullptr;
	}
      FILE *fp = fdopen (fd, "w");
      if (fp == nullptr)
	{
	  const int err = errno;
	  close (fd);
	  std::fprintf (stderr, "volmap: cannot open output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (err));
	  return nullptr;
	}
      return fp;
    }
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
	outfp = openSafeOutputFile (opts, vols);
	if (outfp == nullptr)
	  {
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
