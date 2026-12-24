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

#include "core/DatabaseConfig.hpp"
#include "core/FormatUtil.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/VolumeLayout.hpp"

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    bool endsWithVinf (const std::string &s) noexcept
    {
      return s.size () > 5 && s.compare (s.size () - 5, 5, "_vinf") == 0;
    }

    std::string canonicalOrRaw (const std::string &p)
    {
      char buf[PATH_MAX];
      if (realpath (p.c_str (), buf) != nullptr)
	{
	  return buf;
	}
      return p;
    }

    bool sameFileEntity (const std::string &a, const std::string &b)
    {
      if (a == b || canonicalOrRaw (a) == canonicalOrRaw (b))
	{
	  return true;
	}
      struct stat sa{}, sb{};
      return (stat (a.c_str (), &sa) == 0 && stat (b.c_str (), &sb) == 0
	      && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino);
    }

    bool isVinfContent (const std::string &path)
    {
      FILE *fp = std::fopen (path.c_str (), "rb");
      if (fp == nullptr)
	{
	  return false;
	}
      char buf[8192];
      const size_t n = std::fread (buf, 1, sizeof (buf) - 1, fp);
      std::fclose (fp);
      if (n == 0)
	{
	  return endsWithVinf (path);
	}
      if (std::memchr (buf, '\0', n) != nullptr)
	{
	  return false;
	}
      buf[n] = '\0';

      size_t parseLen = n;
      if (n == sizeof (buf) - 1)
	{
	  for (size_t k = n; k > 0; k--)
	    {
	      if (buf[k - 1] == '\n')
		{
		  parseLen = k;
		  break;
		}
	    }
	}

      int vinfLines = 0;
      size_t pos = 0;
      while (pos < parseLen)
	{
	  size_t eol = pos;
	  while (eol < parseLen && buf[eol] != '\n' && buf[eol] != '\r')
	    {
	      eol++;
	    }
	  std::string line (buf + pos, eol - pos);
	  pos = eol + 1;

	  size_t first = 0;
	  while (first < line.size () && (line[first] == ' ' || line[first] == '\t'))
	    {
	      first++;
	    }
	  if (first >= line.size () || line[first] == '#')
	    {
	      continue;
	    }
	  int id = 0;
	  char p[PATH_MAX];
	  int nch = 0;
	  if (std::sscanf (line.c_str () + first, "%d %4095s %n", &id, p, &nch) >= 2
	      && static_cast<size_t> (nch) == line.size () - first)
	    {
	      vinfLines++;
	    }
	  else
	    {
	      return false;
	    }
	}
      return vinfLines > 0;
    }

    bool vinfContainsFile (const std::string &vinfPath, const std::string &targetPath)
    {
      FILE *fp = std::fopen (vinfPath.c_str (), "r");
      if (fp == nullptr)
	{
	  return false;
	}
      char line[PATH_MAX + 64];
      bool matched = false;
      while (std::fgets (line, sizeof (line), fp) != nullptr)
	{
	  int id = 0;
	  char path[PATH_MAX];
	  if (std::sscanf (line, " %d %4095s", &id, path) == 2 && id >= 0 && sameFileEntity (path, targetPath))
	    {
	      matched = true;
	      break;
	    }
	}
      std::fclose (fp);
      return matched;
    }

    bool lookupInDatabasesTxt (const std::string &dbTxtPath, const std::string &dbName,
			       std::vector<std::string> &vinfPathsOut, int &errOut)
    {
      errOut = 0;
      FILE *fp = std::fopen (dbTxtPath.c_str (), "r");
      if (fp == nullptr)
	{
	  errOut = errno;
	  return false;
	}
      char line[4096];
      while (std::fgets (line, sizeof (line), fp) != nullptr)
	{
	  char name[1024], vol[2048];
	  if (line[0] == '#' || std::sscanf (line, " %1023s %2047s", name, vol) != 2)
	    {
	      continue;
	    }
	  if (dbName == name)
	    {
	      vinfPathsOut.push_back (std::string (vol) + "/" + name + "_vinf");
	    }
	}
      std::fclose (fp);
      return true;
    }

    pid_t detectRunningServerPidForCandidate (const ResolvedInput &cand)
    {
      std::string lgPath;
      if (cand.kind == ResolvedInputKind::Vinf)
	{
	  if (!DatabaseConfig::findPathInVinf (cand.path, kActiveLogVolId, lgPath))
	    {
	      return 0;
	    }
	}
      else
	{
	  const size_t sl = cand.path.rfind ('/');
	  const std::string dir = (sl != std::string::npos) ? cand.path.substr (0, sl) : ".";
	  lgPath = (dir == "/") ? ("/" + cand.dbName + "_lgat") : (dir + "/" + cand.dbName + "_lgat");
	}
      const int fd = open (lgPath.c_str (), O_RDONLY);
      if (fd < 0)
	{
	  return 0;
	}
      struct flock fl;
      std::memset (&fl, 0, sizeof (fl));
      fl.l_type = F_WRLCK;
      fl.l_whence = SEEK_SET;
      const int rc = fcntl (fd, F_GETLK, &fl);
      close (fd);
      if (rc != 0 || fl.l_type == F_UNLCK || fl.l_pid <= 0)
	{
	  return 0;
	}
      char procPath[64];
      std::snprintf (procPath, sizeof (procPath), "/proc/%ld/cmdline", static_cast<long> (fl.l_pid));
      const int pfd = open (procPath, O_RDONLY);
      if (pfd < 0)
	{
	  return 0;
	}
      char cmd[512];
      const ssize_t n = read (pfd, cmd, sizeof (cmd) - 1);
      close (pfd);
      if (n <= 0)
	{
	  return 0;
	}
      cmd[n] = '\0';
      if (std::strcmp (FormatUtil::basenameOf (cmd), "cub_server") != 0)
	{
	  return 0;
	}
      return fl.l_pid;
    }
  } // namespace

  const char *LogHeaderInfo::shutdownName () const noexcept
  {
    return (shutdownState == 1) ? "clean" : (shutdownState == 0) ? "not_clean" : "unknown";
  }

  bool DatabaseConfig::resolveInput (const std::string &arg, ResolvedInput &out)
  {
    out = ResolvedInput{};
    if (arg.empty ())
      {
	std::fprintf (stderr, "volmap: empty database or file argument\n");
	return false;
      }

    /* Paths containing '/' must exist as regular files (never fall through to DB-name lookup),
     * and bare filenames whose content is already vinf format are accepted directly. */
    const bool hasSlash = (arg.find ('/') != std::string::npos);
    struct stat st{};
    if (hasSlash)
      {
	if (stat (arg.c_str (), &st) != 0)
	  {
	    std::fprintf (stderr, "volmap: cannot open '%s': %s\n", arg.c_str (), std::strerror (errno));
	    return false;
	  }
	if (!S_ISREG (st.st_mode))
	  {
	    std::fprintf (stderr, "volmap: '%s' is not a regular file\n", arg.c_str ());
	    return false;
	  }
	std::string nm = FormatUtil::basenameOf (arg.c_str ());
	if (isVinfContent (arg))
	  {
	    if (endsWithVinf (nm))
	      {
		nm.erase (nm.size () - 5);
	      }
	    out.kind = ResolvedInputKind::Vinf;
	  }
	else
	  {
	    out.kind = ResolvedInputKind::VolumeFile;
	  }
	out.path = arg;
	out.dbName = nm;
	return true;
      }

    if (stat (arg.c_str (), &st) == 0 && S_ISREG (st.st_mode) && isVinfContent (arg))
      {
	std::string nm = FormatUtil::basenameOf (arg.c_str ());
	if (endsWithVinf (nm))
	  {
	    nm.erase (nm.size () - 5);
	  }
	out.kind = ResolvedInputKind::Vinf;
	out.path = arg;
	out.dbName = nm;
	return true;
      }

    /* Bare DB name: search databases.txt and cwd in order, rejecting ambiguity or missing DBs. */
    struct CandidateEntry
    {
      ResolvedInput input;
      bool fromDatabasesTxt = false;
    };
    std::vector<std::string> tried;
    std::vector<CandidateEntry> candidates;
    auto addCandidate = [&] (const ResolvedInput &cand, bool fromDbTxt) {
      for (const auto &ex : candidates)
	{
	  if (sameFileEntity (ex.input.path, cand.path))
	    {
	      return;
	    }
	  if (cand.kind == ResolvedInputKind::VolumeFile && ex.input.kind == ResolvedInputKind::Vinf
	      && vinfContainsFile (ex.input.path, cand.path))
	    {
	      return;
	    }
	}
      candidates.push_back (CandidateEntry{cand, fromDbTxt});
    };

    const char *dbs = std::getenv ("CUBRID_DATABASES");
    std::string txt1;
    if (dbs != nullptr && dbs[0] != '\0')
      {
	txt1 = std::string (dbs) + "/databases.txt";
	std::vector<std::string> hits;
	int openErr = 0;
	if (lookupInDatabasesTxt (txt1, arg, hits, openErr))
	  {
	    tried.push_back (txt1);
	  }
	else
	  {
	    tried.push_back (txt1 + " (" + std::strerror (openErr) + ")");
	  }
	for (const auto &vp : hits)
	  {
	    addCandidate (ResolvedInput{ResolvedInputKind::Vinf, vp, arg}, true);
	  }
      }
    else
      {
	tried.push_back ("$CUBRID_DATABASES/databases.txt (CUBRID_DATABASES unset)");
      }

    const char *cub = std::getenv ("CUBRID");
    if (cub != nullptr && cub[0] != '\0')
      {
	const std::string txt2 = std::string (cub) + "/databases/databases.txt";
	if (txt1.empty () || !sameFileEntity (txt1, txt2))
	  {
	    std::vector<std::string> hits;
	    int openErr = 0;
	    if (lookupInDatabasesTxt (txt2, arg, hits, openErr))
	      {
		tried.push_back (txt2);
	      }
	    else
	      {
		tried.push_back (txt2 + " (" + std::strerror (openErr) + ")");
	      }
	    for (const auto &vp : hits)
	      {
		addCandidate (ResolvedInput{ResolvedInputKind::Vinf, vp, arg}, true);
	      }
	  }
      }
    else
      {
	tried.push_back ("$CUBRID/databases/databases.txt (CUBRID unset)");
      }

    const std::string localVinf = "./" + arg + "_vinf";
    tried.push_back (localVinf);
    if (stat (localVinf.c_str (), &st) == 0 && S_ISREG (st.st_mode) && isVinfContent (localVinf))
      {
	addCandidate (ResolvedInput{ResolvedInputKind::Vinf, localVinf, arg}, false);
      }

    const std::string localVol = "./" + arg;
    VolumeChainHeader localHdr;
    if (stat (localVol.c_str (), &st) == 0 && S_ISREG (st.st_mode) && !isVinfContent (localVol))
      {
	if (VolumeLayoutDetector::readChainHeaderFromFile (localVol, localHdr) && localHdr.valid)
	  {
	    tried.push_back (localVol);
	    addCandidate (ResolvedInput{ResolvedInputKind::VolumeFile, localVol, arg}, false);
	  }
	else
	  {
	    tried.push_back (localVol + " (exists, header unrecognized - specify " + localVol + " to inspect)");
	  }
      }
    else
      {
	tried.push_back (localVol);
      }

    if (candidates.size () > 1)
      {
	std::fprintf (stderr, "volmap: ambiguous database '%s' - multiple candidates matched:\n", arg.c_str ());
	std::string localHints;
	for (const auto &c : candidates)
	  {
	    std::string meta = (c.input.kind == ResolvedInputKind::Vinf) ? "vinf" : "volume";
	    if (c.fromDatabasesTxt)
	      {
		meta += ", registered in databases.txt";
	      }
	    const pid_t srvPid = detectRunningServerPidForCandidate (c.input);
	    if (srvPid > 0)
	      {
		meta += ", server running pid " + std::to_string (static_cast<long> (srvPid));
	      }
	    std::fprintf (stderr, "  %s (%s)\n", c.input.path.c_str (), meta.c_str ());
	    if (c.input.path.compare (0, 2, "./") == 0)
	      {
		if (!localHints.empty ())
		  {
		    localHints += ", ";
		  }
		localHints += c.input.path;
	      }
	  }
	if (!localHints.empty ())
	  {
	    std::fprintf (stderr, "Specify %s or a full path to select one.\n", localHints.c_str ());
	  }
	else
	  {
	    std::fprintf (stderr, "Specify a full path to select one.\n");
	  }
	return false;
      }
    if (candidates.empty ())
      {
	std::fprintf (stderr, "volmap: unknown database '%s' - tried:\n", arg.c_str ());
	for (const auto &t : tried)
	  {
	    std::fprintf (stderr, "  %s\n", t.c_str ());
	  }
	return false;
      }

    out = std::move (candidates[0].input);
    return true;
  }

  bool DatabaseConfig::readVinfEntries (const std::string &vinfPath, std::vector<VinfEntry> &entriesOut, bool quiet)
  {
    entriesOut.clear ();
    FILE *fp = std::fopen (vinfPath.c_str (), "r");
    if (fp == nullptr)
      {
	if (!quiet)
	  {
	    std::fprintf (stderr, "volmap: cannot open %s: %s\n", vinfPath.c_str (), std::strerror (errno));
	  }
	return false;
      }
    char line[PATH_MAX + 64];
    while (std::fgets (line, sizeof (line), fp) != nullptr)
      {
	int id = 0;
	char path[PATH_MAX];
	if (std::sscanf (line, " %d %4095s", &id, path) == 2)
	  {
	    entriesOut.push_back (VinfEntry{id, path});
	  }
      }
    std::fclose (fp);
    return true;
  }

  bool DatabaseConfig::findPathInVinf (const std::string &vinfPath, int wantVolId, std::string &pathOut)
  {
    if (vinfPath.empty ())
      {
	return false;
      }
    FILE *fp = std::fopen (vinfPath.c_str (), "r");
    if (fp == nullptr)
      {
	return false;
      }
    char line[PATH_MAX + 64];
    bool found = false;
    while (std::fgets (line, sizeof (line), fp) != nullptr)
      {
	int id = 0;
	char path[PATH_MAX];
	if (std::sscanf (line, " %d %4095s", &id, path) == 2 && id == wantVolId)
	  {
	    pathOut = path;
	    found = true;
	    break;
	  }
      }
    std::fclose (fp);
    return found;
  }

  namespace
  {
    std::string resolveCubridConfPath ()
    {
      const char *env = std::getenv ("CUBRID_CONF_FILE");
      if (env != nullptr && env[0] != '\0')
	{
	  return env;
	}
      const char *root = std::getenv ("CUBRID");
      if (root == nullptr || root[0] == '\0')
	{
	  return "";
	}
      return std::string (root) + "/conf/cubrid.conf";
    }

    bool readConfParam (const std::string &confPath, const std::string &dbName, const char *paramName,
			std::string &valOut)
    {
      valOut.clear ();
      if (confPath.empty () || paramName == nullptr)
	{
	  return false;
	}
      FILE *fp = std::fopen (confPath.c_str (), "r");
      if (fp == nullptr)
	{
	  return false;
	}

      const size_t plen = std::strlen (paramName);
      const std::string wantSection = "[@" + dbName + "]";
      bool inCommon = false;
      bool inDb = false;
      bool fromDb = false;
      bool found = false;
      char line[PATH_MAX + 64];

      while (std::fgets (line, sizeof (line), fp) != nullptr)
	{
	  char *s = line;
	  while (*s == ' ' || *s == '\t')
	    {
	      s++;
	    }
	  if (*s == '#' || *s == '\n' || *s == '\0')
	    {
	      continue;
	    }
	  if (*s == '[')
	    {
	      char *e = std::strchr (s, ']');
	      if (e != nullptr)
		{
		  e[1] = '\0';
		}
	      inCommon = (strncasecmp (s, "[common]", 8) == 0);
	      inDb = (!dbName.empty () && strcasecmp (s, wantSection.c_str ()) == 0);
	      continue;
	    }
	  if ((!inCommon && !inDb) || strncasecmp (s, paramName, plen) != 0)
	    {
	      continue;
	    }
	  s += plen;
	  while (*s == ' ' || *s == '\t')
	    {
	      s++;
	    }
	  if (*s != '=')
	    {
	      continue;
	    }
	  s++;
	  while (*s == ' ' || *s == '\t')
	    {
	      s++;
	    }
	  char *e = s;
	  if (*s == '"' || *s == '\'')
	    {
	      const char q = *s++;
	      e = s;
	      while (*e != '\0' && *e != q)
		{
		  e++;
		}
	    }
	  else
	    {
	      while (*e != '\0' && *e != '#' && *e != ';' && *e != '\n' && *e != '\r')
		{
		  e++;
		}
	      while (e > s && (e[-1] == ' ' || e[-1] == '\t'))
		{
		  e--;
		}
	    }
	  *e = '\0';
	  if (*s == '\0')
	    {
	      continue;
	    }
	  if (inDb || !fromDb)
	    {
	      valOut = s;
	      found = true;
	      fromDb = inDb;
	    }
	}
      std::fclose (fp);
      return found;
    }
  } // namespace

  bool DatabaseConfig::readTempVolumePath (const std::string &dbName, std::string &pathOut)
  {
    return readConfParam (resolveCubridConfPath (), dbName, "temp_volume_path", pathOut);
  }

  bool DatabaseConfig::readTdeKeysFilePath (const std::string &dbName, std::string &pathOut)
  {
    return readConfParam (resolveCubridConfPath (), dbName, "tde_keys_file_path", pathOut);
  }

  bool DatabaseConfig::readHaCopyLogBase (const std::string &dbName, std::string &pathOut)
  {
    pathOut.clear ();
    const char *root = std::getenv ("CUBRID");
    if (root == nullptr || root[0] == '\0')
      {
	return false;
      }
    return readConfParam (std::string (root) + "/conf/cubrid_ha.conf", dbName, "ha_copy_log_base", pathOut);
  }

  namespace
  {
    bool isValidCubridRelease (const char *s, size_t len) noexcept
    {
      if (s == nullptr || len < 3)
	{
	  return false;
	}
      size_t p = 0;
      if (!std::isdigit (static_cast<unsigned char> (s[p])))
	{
	  return false;
	}
      int64_t maj = 0;
      while (p < len && std::isdigit (static_cast<unsigned char> (s[p])))
	{
	  maj = maj * 10 + (s[p] - '0');
	  if (maj > 99)
	    {
	      return false;
	    }
	  p++;
	}
      if (p >= len || s[p] != '.')
	{
	  return false;
	}
      p++;
      if (p >= len || !std::isdigit (static_cast<unsigned char> (s[p])))
	{
	  return false;
	}
      int64_t min = 0;
      while (p < len && std::isdigit (static_cast<unsigned char> (s[p])))
	{
	  min = min * 10 + (s[p] - '0');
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
      while (p < len)
	{
	  if (s[p] != '.')
	    {
	      return false;
	    }
	  p++;
	  if (p >= len || !std::isdigit (static_cast<unsigned char> (s[p])))
	    {
	      return false;
	    }
	  while (p < len && std::isdigit (static_cast<unsigned char> (s[p])))
	    {
	      p++;
	    }
	}
      return true;
    }
  } // namespace

  LogHeaderInfo DatabaseConfig::readActiveLogHeaderFromPath (const std::string &lgatPath)
  {
    LogHeaderInfo info;
    if (lgatPath.empty ())
      {
	return info;
      }
    FILE *fp = std::fopen (lgatPath.c_str (), "rb");
    if (fp == nullptr)
      {
	return info;
      }
    unsigned char buf[512];
    const size_t n = std::fread (buf, 1, sizeof (buf), fp);
    std::fclose (fp);

    static constexpr char kLogActiveMagic[] = "CUBRID/LogActive";
    static constexpr size_t kLogActiveMagicLen = sizeof (kLogActiveMagic) - 1;
    size_t scanStart = n;
    for (size_t off = 0; off + kLogActiveMagicLen <= n; off++)
      {
	if (std::memcmp (buf + off, kLogActiveMagic, kLogActiveMagicLen) == 0)
	  {
	    scanStart = off + 25;
	    break;
	  }
      }
    if (scanStart >= n)
      {
	return info;
      }

    LogHeaderInfo fallback;
    for (size_t i = scanStart; i + 2 < n; i++)
      {
	if (!std::isdigit (buf[i]) || (i > scanStart && (std::isdigit (buf[i - 1]) || buf[i - 1] == '.')))
	  {
	    continue;
	  }
	size_t j = i;
	while (j < n && (std::isdigit (buf[j]) || buf[j] == '.'))
	  {
	    j++;
	  }
	if (j - i >= 3 && j - i < 15 && j < n && buf[j] == '\0'
	    && isValidCubridRelease (reinterpret_cast<const char *> (buf + i), j - i))
	  {
	    LogHeaderInfo cand;
	    cand.release.assign (reinterpret_cast<const char *> (buf + i), j - i);
	    cand.found = true;
	    if (i + 25 <= n)
	      {
		INT16 iop = 0, logp = 0;
		std::memcpy (&iop, buf + i + 20, sizeof (iop));
		std::memcpy (&logp, buf + i + 22, sizeof (logp));
		if ((iop == 4096 || iop == 8192 || iop == 16384)
		    && (logp == 4096 || logp == 8192 || logp == 16384)
		    && buf[i + 24] <= 1)
		  {
		    cand.shutdownState = buf[i + 24];
		    cand.verified = true;
		    return cand;
		  }
	      }
	    if (!fallback.found)
	      {
		fallback = std::move (cand);
	      }
	  }
      }
    return fallback;
  }

  LogHeaderInfo DatabaseConfig::readActiveLogHeader (const std::string &vinfPath)
  {
    LogHeaderInfo info;
    if (vinfPath.empty ())
      {
	return info;
      }

    std::string lgatPath;
    if (!findPathInVinf (vinfPath, kActiveLogVolId, lgatPath))
      {
	const size_t slash = vinfPath.rfind ('/');
	const size_t baseStart = (slash == std::string::npos) ? 0 : (slash + 1);
	if (vinfPath.size () - baseStart <= 5 || vinfPath.compare (vinfPath.size () - 5, 5, "_vinf") != 0)
	  {
	    return info;
	  }
	const size_t suffixPos = vinfPath.size () - 5;
	lgatPath = vinfPath.substr (0, suffixPos) + "_lgat";
      }

    return readActiveLogHeaderFromPath (lgatPath);
  }

  bool DatabaseConfig::readActiveLogLsa (const std::string &lgatPath, ActiveLogLsaSnapshot &out)
  {
    out = ActiveLogLsaSnapshot{};
    if (lgatPath.empty ())
      {
	return false;
      }
    const int fd = open (lgatPath.c_str (), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      {
	return false;
      }
    unsigned char buf[512];
    const ssize_t got = pread (fd, buf, sizeof (buf), 0);
    close (fd);
    if (got <= 0)
      {
	return false;
      }
    const size_t n = static_cast<size_t> (got);
    static constexpr char kLogActiveMagic[] = "CUBRID/LogActive";
    static constexpr size_t kLogActiveMagicLen = sizeof (kLogActiveMagic) - 1;
    size_t scanStart = n;
    for (size_t off = 0; off + kLogActiveMagicLen <= n; off++)
      {
	if (std::memcmp (buf + off, kLogActiveMagic, kLogActiveMagicLen) == 0)
	  {
	    scanStart = off + 25;
	    break;
	  }
      }
    if (scanStart >= n)
      {
	return false;
      }
    for (size_t i = scanStart; i + 80 <= n; i++)
      {
	if (!std::isdigit (buf[i]) || (i > scanStart && (std::isdigit (buf[i - 1]) || buf[i - 1] == '.')))
	  {
	    continue;
	  }
	size_t j = i;
	while (j < n && (std::isdigit (buf[j]) || buf[j] == '.'))
	  {
	    j++;
	  }
	if (j - i >= 3 && j - i < 15 && j < n && buf[j] == '\0'
	    && isValidCubridRelease (reinterpret_cast<const char *> (buf + i), j - i))
	  {
	    INT16 iop = 0, logp = 0;
	    std::memcpy (&iop, buf + i + 20, sizeof (iop));
	    std::memcpy (&logp, buf + i + 22, sizeof (logp));
	    if ((iop == 4096 || iop == 8192 || iop == 16384)
		&& (logp == 4096 || logp == 8192 || logp == 16384)
		&& buf[i + 24] <= 1)
	      {
		/* Verified identical across CUBRID 10.1-11.5 relative to db_release:
		 * +32 mvcc_next_id, +64 append_lsa, +72 chkpt_lsa. */
		std::memcpy (&out.mvccNextId, buf + i + 32, sizeof (out.mvccNextId));
		std::memcpy (&out.appendLsa, buf + i + 64, sizeof (out.appendLsa));
		std::memcpy (&out.chkptLsa, buf + i + 72, sizeof (out.chkptLsa));
		out.valid = true;
		return true;
	      }
	  }
      }
    return false;
  }
} // namespace cub_volmap
