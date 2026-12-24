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

#include "core/Options.hpp"
#include "storage/VolumeLayout.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <getopt.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    enum LongOptCode
    {
      OPT_DEEP = 10850,
      OPT_FULL_SWEEP,
      OPT_PLAIN,
      OPT_WIDE,
      OPT_CHECK,
      OPT_FORMAT,
      OPT_TICK,
      OPT_WARN_IDLE,
      OPT_TEMP_PATH,
      OPT_NO_TRACKER,
      OPT_IO_LIMIT,
      OPT_VERSION
    };

    bool parseStrictInt (const char *s, long long &out)
    {
      if (s == nullptr || s[0] == '\0')
	{
	  return false;
	}
      errno = 0;
      char *end = nullptr;
      long long val = std::strtoll (s, &end, 10);
      if (errno != 0 || end == s || *end != '\0')
	{
	  return false;
	}
      out = val;
      return true;
    }

    bool parseVolumeList (const char *volList, VolIdFilter &filter)
    {
      if (volList == nullptr || volList[0] == '\0')
	{
	  std::fprintf (stderr, "volmap: -V: '' is not a list of volume ids\n");
	  return false;
	}
      filter.enable ();
      const char *p = volList;
      while (true)
	{
	  errno = 0;
	  char *end = nullptr;
	  long v = std::strtol (p, &end, 10);
	  if (errno != 0 || end == p || (*end != ',' && *end != '\0'))
	    {
	      std::fprintf (stderr, "volmap: -V: '%s' is not a list of volume ids\n", volList);
	      return false;
	    }
	  if (v < 0 || v > kMaxVolId)
	    {
	      std::fprintf (stderr, "volmap: -V: volume id %ld is out of range (0..%d)\n", v, kMaxVolId);
	      return false;
	    }
	  filter.select (static_cast<int> (v));
	  if (*end == '\0')
	    {
	      break;
	    }
	  p = end + 1;
	  if (*p == '\0')
	    {
	      std::fprintf (stderr, "volmap: -V: '%s' is not a list of volume ids\n", volList);
	      return false;
	    }
	}
      return true;
    }
  } // namespace

  void VolIdFilter::select (int volid)
  {
    if (volid < 0 || volid > kMaxVolId)
      {
	return;
      }
    if (!bits_.test (static_cast<size_t> (volid)))
      {
	bits_.set (static_cast<size_t> (volid));
	requested_.push_back (volid);
      }
  }

  bool VolIdFilter::isSelected (int volid) const noexcept
  {
    if (!enabled_)
      {
	return true;
      }
    if (volid < 0 || volid > kMaxVolId)
      {
	return false;
      }
    return bits_.test (static_cast<size_t> (volid));
  }

  void Options::finalize ()
  {
    /* Derive dbName from dbArg (strip directory and trailing "_vinf"). */
    const size_t slash = dbArg.rfind ('/');
    dbName = (slash != std::string::npos) ? dbArg.substr (slash + 1) : dbArg;
    if (dbName.size () > 5 && dbName.compare (dbName.size () - 5, 5, "_vinf") == 0)
      {
	dbName.erase (dbName.size () - 5);
      }

    if (width <= 0)
      {
	struct winsize ws;
	width = 80;
	if (ioctl (fileno (stdout), TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
	  {
	    width = ws.ws_col;
	  }
	if (wide)
	  {
	    width = 140;
	  }
      }
    if (width < 8)
      {
	width = 8;
      }
    if (width > 240)
      {
	width = 240;
      }
    width -= width % 8;
    if (width < 8)
      {
	width = 8;
      }
    if (rows < 1 || rows > 64)
      {
	rows = 20;
      }
    if (!outputFile.empty ())
      {
	plain = true;
      }
  }

  void OptionParser::printUsage (const char *argv0)
  {
    const char *prog = (argv0 != nullptr && argv0[0] != '\0') ? argv0 : "cub_volmap";
    const char *slash = std::strrchr (prog, '/');
    if (slash != nullptr && slash[1] != '\0')
      {
	prog = slash + 1;
      }
    std::fprintf (
      stderr,
      "usage: %s [OPTIONS] database-name|vinf-path|volume-file\n"
      "  -o, --output-file=FILE   write output to FILE\n"
      "  -w, --width=N            grid columns (default: terminal width, max 240)\n"
      "      --wide               use 136 columns (140 snapped to 8) - batch only\n"
      "  -r, --rows=N             grid rows per volume (default 20)\n"
      "  -f, --full               one cell per page, unlimited rows\n"
      "  -i, --interactive        full-screen browser: mouse to inspect, </> volume, q quit\n"
      "  -m, --residency          background shade shows OS page-cache residency (mincore)\n"
      "  -B, --bufmap=FILE        overlay cub_server's buffer pool from a cub_top --bcb-dump snapshot\n"
      "                           (teal bg = buffered, purple bg = buffered and not yet on the volume; interactive: b toggles, reloads on tick)\n"
      "      --check              append an integrity findings report (exit 2 on any finding)\n"
      "      --format=json        machine-readable output (volumes, files, findings, schema_version)\n"
      "      --deep               full scan: record density + forwarding ratio\n"
      "      --io-limit=MB/S      self read-rate cap for --deep and TUI scan (default 0 = unlimited)\n"
      "      --full-sweep         probe every page of every unowned sector (by default only when\n"
      "                           there are at most 256 of them)\n"
      "      --no-tracker         do not read the engine's file tracker; find files by probing the\n"
      "                           first page of every reserved sector (the tracker is tried first by default)\n"
      "      --plain              ASCII output without ANSI colors\n"
      "      --tick=SEC           interactive auto-refresh period in seconds (default 2)\n"
      "      --warn-idle=PCT      report permanent volumes whose idle space >= PCT%% as a finding (exit 2;\n"
      "                           without --check, only idle_over_threshold triggers exit 2)\n"
      "      --temp-path=DIR      also scan DIR for temp volumes (default: temp_volume_path\n"
      "                           from cubrid.conf, else the database directory)\n"
      "  -V, --volume=N[,N...]    show only the given volume ids\n"
      "      --version            show version and engine header info\n"
      "  -h, --help               show this help\n",
      prog);
  }

  void OptionParser::printVersion ()
  {
#ifndef VOLMAP_VERSION
#define VOLMAP_VERSION "0.7"
#endif
#ifndef VOLMAP_HEADER_REF
#define VOLMAP_HEADER_REF "unknown"
#endif
#ifndef VOLMAP_HEADER_VERSION
#define VOLMAP_HEADER_VERSION "unknown"
#endif
#ifndef VOLMAP_HEADER_ORIGIN
#ifdef VOLMAP_HEADER_EXTERNAL
#define VOLMAP_HEADER_ORIGIN "external SRC"
#else
#define VOLMAP_HEADER_ORIGIN "vendored"
#endif
#endif
    std::printf ("cub_volmap %s (headers: %s, CUBRID %s, %s; supported volumes: %s)\n", VOLMAP_VERSION,
		 VOLMAP_HEADER_REF, VOLMAP_HEADER_VERSION, VOLMAP_HEADER_ORIGIN,
		 VolumeLayoutDetector::supportedRangeString ().c_str ());
  }

  ParseStatus OptionParser::parse (int argc, char **argv, Options &out)
  {
    static struct option longopts[] = {
      {"output-file", required_argument, nullptr, 'o'},
      {"width", required_argument, nullptr, 'w'},
      {"rows", required_argument, nullptr, 'r'},
      {"deep", no_argument, nullptr, OPT_DEEP},
      {"full-sweep", no_argument, nullptr, OPT_FULL_SWEEP},
      {"plain", no_argument, nullptr, OPT_PLAIN},
      {"volume", required_argument, nullptr, 'V'},
      {"wide", no_argument, nullptr, OPT_WIDE},
      {"full", no_argument, nullptr, 'f'},
      {"interactive", no_argument, nullptr, 'i'},
      {"residency", no_argument, nullptr, 'm'},
      {"bufmap", required_argument, nullptr, 'B'},
      {"check", no_argument, nullptr, OPT_CHECK},
      {"format", required_argument, nullptr, OPT_FORMAT},
      {"tick", required_argument, nullptr, OPT_TICK},
      {"warn-idle", required_argument, nullptr, OPT_WARN_IDLE},
      {"temp-path", required_argument, nullptr, OPT_TEMP_PATH},
      {"no-tracker", no_argument, nullptr, OPT_NO_TRACKER},
      {"io-limit", required_argument, nullptr, OPT_IO_LIMIT},
      {"version", no_argument, nullptr, OPT_VERSION},
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0}
    };

    optind = 1;
    int opt;
    while ((opt = getopt_long (argc, argv, "o:w:r:V:B:fimh", longopts, nullptr)) != -1)
      {
	long long v = 0;
	switch (opt)
	  {
	  case 'o':
	    if (optarg == nullptr || optarg[0] == '\0')
	      {
		std::fprintf (stderr, "volmap: -o/--output-file requires a non-empty path\n");
		return ParseStatus::Error;
	      }
	    out.outputFile = optarg;
	    break;
	  case 'w':
	    if (!parseStrictInt (optarg, v) || v < 0 || v > 10000)
	      {
		std::fprintf (stderr, "volmap: --width: '%s' is not a valid column count\n", optarg);
		return ParseStatus::Error;
	      }
	    out.width = static_cast<int> (v);
	    break;
	  case 'r':
	    if (!parseStrictInt (optarg, v) || v < 1 || v > 64)
	      {
		std::fprintf (stderr, "volmap: --rows: '%s' is out of range (1..64)\n", optarg);
		return ParseStatus::Error;
	      }
	    out.rows = static_cast<int> (v);
	    break;
	  case 'V':
	    if (!parseVolumeList (optarg, out.volFilter))
	      {
		return ParseStatus::Error;
	      }
	    break;
	  case 'B':
	    if (optarg == nullptr || optarg[0] == '\0')
	      {
		std::fprintf (stderr, "volmap: -B/--bufmap requires a non-empty path\n");
		return ParseStatus::Error;
	      }
	    out.bufmapPath = optarg;
	    out.bufmap = true;
	    break;
	  case 'f':
	    out.full = true;
	    break;
	  case 'i':
	    out.interactive = true;
	    break;
	  case 'm':
	    out.residency = true;
	    break;
	  case 'h':
	    out.help = true;
	    return ParseStatus::Help;
	  case OPT_DEEP:
	    out.deep = true;
	    break;
	  case OPT_FULL_SWEEP:
	    out.fullSweep = true;
	    break;
	  case OPT_PLAIN:
	    out.plain = true;
	    break;
	  case OPT_WIDE:
	    out.wide = true;
	    break;
	  case OPT_CHECK:
	    out.check = true;
	    break;
	  case OPT_FORMAT:
	    if (std::strcmp (optarg, "json") != 0)
	      {
		std::fprintf (stderr, "volmap: unknown --format '%s' (only 'json')\n", optarg);
		return ParseStatus::Error;
	      }
	    out.json = true;
	    break;
	  case OPT_TICK:
	    if (!parseStrictInt (optarg, v) || v < 1 || v > 3600)
	      {
		std::fprintf (stderr, "volmap: --tick: '%s' is out of range (1..3600)\n", optarg);
		return ParseStatus::Error;
	      }
	    out.tickSec = static_cast<int> (v);
	    break;
	  case OPT_WARN_IDLE:
	    if (!parseStrictInt (optarg, v) || v < 1 || v > 100)
	      {
		std::fprintf (stderr, "volmap: --warn-idle: '%s' is out of range (1..100)\n", optarg);
		return ParseStatus::Error;
	      }
	    out.warnIdlePct = static_cast<int> (v);
	    break;
	  case OPT_TEMP_PATH:
	    out.tempPath = optarg;
	    break;
	  case OPT_NO_TRACKER:
	    out.noTracker = true;
	    break;
	  case OPT_IO_LIMIT:
	    if (!parseStrictInt (optarg, v) || v < 0 || v > 10000)
	      {
		std::fprintf (stderr, "volmap: --io-limit: '%s' is out of range (0..10000)\n", optarg);
		return ParseStatus::Error;
	      }
	    out.ioLimitMbS = static_cast<int> (v);
	    break;
	  case OPT_VERSION:
	    return ParseStatus::Version;
	  case '?':
	    std::fprintf (stderr, "volmap: try --help for the list of options\n");
	    return ParseStatus::Error;
	  default:
	    break;
	  }
      }

    if (optind >= argc)
      {
	printUsage (argv[0]);
	return ParseStatus::Error;
      }
    if (optind + 1 < argc)
      {
	std::fprintf (stderr, "volmap: unexpected argument '%s' - one database per run\n", argv[optind + 1]);
	return ParseStatus::Error;
      }
    out.dbArg = argv[optind];
    if (out.interactive)
      {
	if (!out.outputFile.empty ())
	  {
	    std::fprintf (stderr, "volmap: -o/--output-file cannot be combined with -i/--interactive\n");
	    return ParseStatus::Error;
	  }
	if (out.json)
	  {
	    std::fprintf (stderr, "volmap: --format=json cannot be combined with -i/--interactive\n");
	    return ParseStatus::Error;
	  }
	if (out.check)
	  {
	    std::fprintf (stderr, "volmap: --check cannot be combined with -i/--interactive\n");
	    return ParseStatus::Error;
	  }
	if (out.warnIdlePct > 0)
	  {
	    std::fprintf (stderr, "volmap: --warn-idle cannot be combined with -i/--interactive\n");
	    return ParseStatus::Error;
	  }
      }
    out.finalize ();
    return ParseStatus::Ok;
  }
} // namespace cub_volmap
