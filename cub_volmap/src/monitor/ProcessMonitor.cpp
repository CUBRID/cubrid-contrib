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

#include "monitor/ProcessMonitor.hpp"
#include "core/DatabaseConfig.hpp"
#include "core/FormatUtil.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace cub_volmap
{
  namespace
  {
    const char *const kUtilNames[] = {
      "backupdb", "restoredb", "checkdb", "compactdb", "vacuumdb", "loaddb", "unloaddb", "addvoldb",
      "optimizedb", "copydb", "deletedb", "renamedb", "diagdb", nullptr
    };

    enum class FdMatchResult
    {
      NotFound,
      Matched,
      Denied
    };

    FdMatchResult processHoldsInode (pid_t pid, dev_t wantDev, ino_t wantIno)
    {
      char dirPath[64];
      std::snprintf (dirPath, sizeof (dirPath), "/proc/%ld/fd", static_cast<long> (pid));
      DIR *d = opendir (dirPath);
      if (d == nullptr)
	{
	  return (errno == EACCES || errno == EPERM) ? FdMatchResult::Denied : FdMatchResult::NotFound;
	}
      const int dfd = dirfd (d);
      FdMatchResult res = FdMatchResult::NotFound;
      struct dirent *de = nullptr;
      while ((de = readdir (d)) != nullptr)
	{
	  if (de->d_name[0] == '.')
	    {
	      continue;
	    }
	  struct stat fst{};
	  if (fstatat (dfd, de->d_name, &fst, 0) == 0 && fst.st_dev == wantDev && fst.st_ino == wantIno)
	    {
	      res = FdMatchResult::Matched;
	      break;
	    }
	}
      closedir (d);
      return res;
    }
  }

  int ProcessMonitor::readCmdline (pid_t pid, char *buf, size_t bufsz, char **argv, int maxargv, bool &deniedOut)
  {
    char path[64];
    std::snprintf (path, sizeof (path), "/proc/%ld/cmdline", static_cast<long> (pid));
    const int fd = open (path, O_RDONLY);
    if (fd < 0)
      {
	if (errno == EACCES || errno == EPERM)
	  {
	    deniedOut = true;
	  }
	return 0;
      }
    const ssize_t n = read (fd, buf, bufsz - 1);
    const int readErr = errno;
    close (fd);
    if (n <= 0)
      {
	if (n < 0 && (readErr == EACCES || readErr == EPERM))
	  {
	    deniedOut = true;
	  }
	return 0;
      }
    buf[n] = '\0';
    int argc = 0;
    for (size_t i = 0; i < static_cast<size_t> (n) && argc < maxargv; i++)
      {
	if (i == 0 || buf[i - 1] == '\0')
	  {
	    argv[argc++] = buf + i;
	  }
      }
    return argc;
  }

  bool ProcessMonitor::readProcStarttime (pid_t pid, long long &startOut, bool &deniedOut)
  {
    startOut = -1;
    char path[64], line[1024];
    std::snprintf (path, sizeof (path), "/proc/%ld/stat", static_cast<long> (pid));
    const int fd = open (path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      {
	if (errno == EACCES || errno == EPERM)
	  {
	    deniedOut = true;
	  }
	return false;
      }
    const ssize_t n = read (fd, line, sizeof (line) - 1);
    const int readErr = errno;
    close (fd);
    if (n <= 0)
      {
	if (n < 0 && (readErr == EACCES || readErr == EPERM))
	  {
	    deniedOut = true;
	  }
	return false;
      }
    line[n] = '\0';
    const char *p = std::strrchr (line, ')');
    if (p == nullptr)
      {
	return false;
      }
    p++;
    for (int field = 3; *p != '\0'; field++)
      {
	while (*p == ' ')
	  {
	    p++;
	  }
	if (field == 22)
	  {
	    startOut = std::atoll (p);
	    return startOut >= 0;
	  }
	while (*p != '\0' && *p != ' ')
	  {
	    p++;
	  }
      }
    return false;
  }

  long ProcessMonitor::readProcessElapsed (pid_t pid)
  {
    double uptime = -1.0;
    FILE *f = std::fopen ("/proc/uptime", "r");
    if (f != nullptr)
      {
	if (std::fscanf (f, "%lf", &uptime) != 1)
	  {
	    uptime = -1.0;
	  }
	std::fclose (f);
      }

    char path[64], line[1024];
    std::snprintf (path, sizeof (path), "/proc/%ld/stat", static_cast<long> (pid));
    f = std::fopen (path, "r");
    if (f == nullptr || std::fgets (line, sizeof (line), f) == nullptr)
      {
	if (f != nullptr)
	  {
	    std::fclose (f);
	  }
	return -1;
      }
    std::fclose (f);

    const char *p = std::strrchr (line, ')');
    if (p == nullptr)
      {
	return -1;
      }
    p++;
    long long start = -1;
    for (int field = 3; *p != '\0'; field++)
      {
	while (*p == ' ')
	  {
	    p++;
	  }
	if (field == 22)
	  {
	    start = std::atoll (p);
	    break;
	  }
	while (*p != '\0' && *p != ' ')
	  {
	    p++;
	  }
      }
    if (start < 0 || uptime < 0)
      {
	return -1;
      }
    return static_cast<long> (uptime - static_cast<double> (start) / static_cast<double> (sysconf (_SC_CLK_TCK)));
  }

  int ProcessMonitor::isServerRegistered (pid_t pid)
  {
    FILE *f = std::fopen ("/proc/net/unix", "r");
    if (f == nullptr)
      {
	return -1;
      }
    char want[64], line[1024];
    std::snprintf (want, sizeof (want), "cubrid_tcp_setup_server%ld", static_cast<long> (pid));
    const size_t wl = std::strlen (want);
    bool found = false;
    while (!found && std::fgets (line, sizeof (line), f) != nullptr)
      {
	const char *hit = std::strstr (line, want);
	found = (hit != nullptr && (hit[wl] == '\n' || hit[wl] == '\0' || hit[wl] == ' '));
      }
    std::fclose (f);
    return found ? 1 : 0;
  }

  namespace
  {
    struct UtilOptSpec
    {
      const char *name;
      const char *shortValOpts;
      const char *const *longValOpts;
    };

    const char *const kBackupdbLong[] = {
      "--dba-password", "--destination-path", "--level", "--output-file", "--sleep-msecs", "--thread-count", nullptr
    };
    const char *const kRestoredbLong[] = {
      "--backup-file-path", "--keys-file-path", "--level", "--output-file", "--up-to-date", nullptr
    };
    const char *const kCheckdbLong[] = {"--dba-password", "--index-name", "--input-file", nullptr};
    const char *const kCompactdbLong[] = {
      "--Instance-lock-timeout", "--class-lock-timeout", "--dba-password", "--input-class-file",
      "--pages-commited-once", nullptr
    };
    const char *const kVacuumdbLong[] = {"--dba-password", "--output-file", nullptr};
    const char *const kLoaddbLong[] = {
      "--data-file", "--error-control-file", "--estimated-size", "--ignore-class-file", "--index-file",
      "--password", "--periodic-commit", "--schema-file", "--schema-file-list", "--table", "--trigger-file",
      "--user", nullptr
    };
    const char *const kUnloaddbLong[] = {
      "--cached-pages", "--data-format", "--estimated-size", "--fetcher-count", "--hash-file",
      "--input-class-file", "--lo-count", "--output-path", "--output-prefix", "--password", "--process",
      "--read-ahead-sectors", "--sampling-test", "--thread-count", "--use-request-pages", "--use-string-buffer",
      "--user", nullptr
    };
    const char *const kAddvoldbLong[] = {
      "--comment", "--db-volume-size", "--dba-password", "--file-path", "--max-writesize-in-sec",
      "--purpose", "--voltype", "--volume-name", nullptr
    };
    const char *const kOptimizedbLong[] = {"--class-name", "--no-histogram-classes", nullptr};
    const char *const kCopydbLong[] = {
      "--control-file", "--extended-volume-path", "--file-path", "--lob-base-path", "--log-path",
      "--server-name", nullptr
    };
    const char *const kDeletedbLong[] = {"--output-file", nullptr};
    const char *const kRenamedbLong[] = {"--control-file", "--extended-volume-path", nullptr};
    const char *const kDiagdbLong[] = {"--class-name", "--dump-type", "--input-file", "--output-file", nullptr};

    /* Per-utility value options extracted from CUBRID 10.1-11.5 utility.h / util_admin.c. */
    const UtilOptSpec kUtilOptSpecs[] = {
      {"backupdb", "Dlopt", kBackupdbLong},
      {"restoredb", "Bdklo", kRestoredbLong},
      {"checkdb", "Iip", kCheckdbLong},
      {"compactdb", "Icip", kCompactdbLong},
      {"vacuumdb", "op", kVacuumdbLong},
      {"loaddb", "cdeipstu", kLoaddbLong},
      {"unloaddb", "Oiptu", kUnloaddbLong},
      {"addvoldb", "Fnpt", kAddvoldbLong},
      {"optimizedb", "n", kOptimizedbLong},
      {"copydb", "BEFLi", kCopydbLong},
      {"deletedb", "o", kDeletedbLong},
      {"renamedb", "Ei", kRenamedbLong},
      {"diagdb", "dino", kDiagdbLong},
    };

    bool isValueOption (const char *utilName, const char *arg) noexcept
    {
      if (utilName == nullptr || arg == nullptr || arg[0] != '-' || arg[1] == '\0')
	{
	  return false;
	}
      const UtilOptSpec *spec = nullptr;
      for (const auto &entry : kUtilOptSpecs)
	{
	  if (std::strcmp (entry.name, utilName) == 0)
	    {
	      spec = &entry;
	      break;
	    }
	}
      if (spec == nullptr)
	{
	  return false;
	}
      if (arg[1] != '-')
	{
	  return arg[2] == '\0' && std::strchr (spec->shortValOpts, arg[1]) != nullptr;
	}
      for (int i = 0; spec->longValOpts[i] != nullptr; i++)
	{
	  if (std::strcmp (arg, spec->longValOpts[i]) == 0)
	    {
	      return true;
	    }
	}
      return false;
    }

    void scanProcOptions (const std::string &opts, bool &restricted, long &gidOut)
    {
      size_t pos = 0;
      while (pos <= opts.size ())
	{
	  size_t comma = opts.find (',', pos);
	  if (comma == std::string::npos)
	    {
	      comma = opts.size ();
	    }
	  const std::string tok = opts.substr (pos, comma - pos);
	  if (tok == "hidepid=0" || tok == "hidepid=off")
	    {
	      restricted = false;
	    }
	  else if (tok == "hidepid=1" || tok == "hidepid=2" || tok == "hidepid=invisible"
		   || tok == "hidepid=noaccess" || tok == "hidepid=ptraceable")
	    {
	      restricted = true;
	    }
	  else if (tok.compare (0, 4, "gid=") == 0)
	    {
	      char *end = nullptr;
	      const long v = std::strtol (tok.c_str () + 4, &end, 10);
	      if (end != tok.c_str () + 4 && *end == '\0' && v >= 0)
		{
		  gidOut = v;
		}
	    }
	  if (comma == opts.size ())
	    {
	      break;
	    }
	  pos = comma + 1;
	}
    }

    bool callerInGroup (gid_t targetGid)
    {
      if (getegid () == targetGid)
	{
	  return true;
	}
      const int ng = getgroups (0, nullptr);
      if (ng <= 0)
	{
	  return false;
	}
      std::vector<gid_t> gids (static_cast<size_t> (ng));
      const int got = getgroups (ng, gids.data ());
      for (int i = 0; i < got; i++)
	{
	  if (gids[static_cast<size_t> (i)] == targetGid)
	    {
	      return true;
	    }
	}
      return false;
    }

    bool isProcHidePidRestricted ()
    {
      FILE *f = std::fopen ("/proc/self/mountinfo", "r");
      if (f == nullptr)
	{
	  return false;
	}
      bool foundProc = false;
      bool restricted = false;
      long procGid = -1;
      char line[4096];
      while (std::fgets (line, sizeof (line), f) != nullptr)
	{
	  std::string s (line);
	  if (!s.empty () && s.back () == '\n')
	    {
	      s.pop_back ();
	    }
	  const size_t sep = s.find (" - ");
	  if (sep == std::string::npos)
	    {
	      continue;
	    }
	  const std::string left = s.substr (0, sep);
	  const std::string right = s.substr (sep + 3);

	  // Split right half: fstype source super_options
	  std::vector<std::string> rfields;
	  for (size_t i = 0; i < right.size ();)
	    {
	      while (i < right.size () && right[i] == ' ')
		{
		  i++;
		}
	      if (i >= right.size ())
		{
		  break;
		}
	      size_t j = right.find (' ', i);
	      if (j == std::string::npos)
		{
		  j = right.size ();
		}
	      rfields.push_back (right.substr (i, j - i));
	      i = j;
	    }
	  if (rfields.size () < 3 || rfields[0] != "proc")
	    {
	      continue;
	    }

	  // Split left half: id parent dev root mount_point mount_options ...
	  std::vector<std::string> lfields;
	  for (size_t i = 0; i < left.size () && lfields.size () < 6;)
	    {
	      while (i < left.size () && left[i] == ' ')
		{
		  i++;
		}
	      if (i >= left.size ())
		{
		  break;
		}
	      size_t j = left.find (' ', i);
	      if (j == std::string::npos)
		{
		  j = left.size ();
		}
	      lfields.push_back (left.substr (i, j - i));
	      i = j;
	    }
	  if (lfields.size () < 6 || lfields[4] != "/proc")
	    {
	      continue;
	    }

	  // The active /proc mount is the last matching entry in mountinfo.
	  foundProc = true;
	  restricted = false;
	  procGid = -1;
	  scanProcOptions (lfields[5], restricted, procGid);
	  scanProcOptions (rfields[2], restricted, procGid);
	}
      std::fclose (f);
      if (!foundProc || !restricted)
	{
	  return false;
	}
      if (procGid >= 0 && callerInGroup (static_cast<gid_t> (procGid)))
	{
	  return false;
	}
      return true;
    }
  } // namespace

  void ProcessMonitor::scan (const std::string &dbName, const std::string &vinfPath, const std::string &dbRelease,
			     const std::string &activeLogPath)
  {
    ProcessSnapshot np;
    np.sampledAt = std::time (nullptr);

    DIR *d = opendir ("/proc");
    if (d == nullptr || dbName.empty ())
      {
	if (d != nullptr)
	  {
	    closedir (d);
	  }
	snap_ = np;
	return;
      }

    if (cachedDbName_ != dbName)
      {
	cachedDbName_ = dbName;
	procCache_.clear ();
	lastRegPid_ = 0;
	lastRegStarttime_ = -1;
	lastRegResult_ = 0;
	regAge_ = 0;
	lastFdLgDev_ = 0;
	lastFdLgIno_ = 0;
	lastFdCands_.clear ();
	lastFdMatchedPid_ = 0;
      }
    scanGen_++;
    np.scanned = true;
    bool sawProcDenied = false;
    std::vector<CandKey> serverCands;
    struct dirent *de = nullptr;
    while ((de = readdir (d)) != nullptr)
      {
	if (de->d_name[0] < '1' || de->d_name[0] > '9')
	  {
	    continue;
	  }
	const pid_t pid = static_cast<pid_t> (std::atol (de->d_name));
	long long stTime = -1;
	const bool haveSt = readProcStarttime (pid, stTime, sawProcDenied);
	if (haveSt)
	  {
	    auto it = procCache_.find (pid);
	    if (it != procCache_.end () && it->second.starttime == stTime)
	      {
		it->second.seenGen = scanGen_;
		if (it->second.isServerForDb)
		  {
		    serverCands.push_back (CandKey{pid, stTime});
		  }
		else if (it->second.utilIdx >= 0)
		  {
		    const long el = readProcessElapsed (pid);
		    if (np.util.empty () || el > np.utilElapsed)
		      {
			np.util = kUtilNames[it->second.utilIdx];
			np.utilPid = pid;
			np.utilElapsed = el;
		      }
		  }
		continue;
	      }
	  }

	char buf[4096];
	char *argv[64];
	const int argc = readCmdline (pid, buf, sizeof (buf), argv, 64, sawProcDenied);
	CachedProcEntry ent;
	ent.starttime = stTime;
	ent.seenGen = scanGen_;
	if (argc >= 2)
	  {
	    const char *a0 = FormatUtil::basenameOf (argv[0]);
	    if (std::strcmp (a0, "cub_server") == 0)
	      {
		if (dbName == argv[1])
		  {
		    ent.isServerForDb = true;
		    serverCands.push_back (CandKey{pid, stTime});
		  }
	      }
	    else if (std::strcmp (a0, "cub_admin") == 0 || std::strcmp (a0, "cubrid") == 0)
	      {
		int ui = 0;
		for (; kUtilNames[ui] != nullptr; ui++)
		  {
		    if (std::strcmp (argv[1], kUtilNames[ui]) == 0)
		      {
			break;
		      }
		  }
		if (kUtilNames[ui] != nullptr)
		  {
		    bool endOfOpts = false;
		    for (int k = 2; k < argc; k++)
		      {
			if (!endOfOpts && std::strcmp (argv[k], "--") == 0)
			  {
			    endOfOpts = true;
			    continue;
			  }
			if (!endOfOpts && isValueOption (kUtilNames[ui], argv[k]))
			  {
			    k++;
			    continue;
			  }
			if ((endOfOpts || argv[k][0] != '-')
			    && (dbName == argv[k]
				|| (std::strncmp (argv[k], dbName.c_str (), dbName.size ()) == 0
				    && argv[k][dbName.size ()] == '@')))
			  {
			    ent.utilIdx = ui;
			    const long el = readProcessElapsed (pid);
			    if (np.util.empty () || el > np.utilElapsed)
			      {
				np.util = kUtilNames[ui];
				np.utilPid = pid;
				np.utilElapsed = el;
			      }
			    break;
			  }
		      }
		  }
	      }
	  }
	if (haveSt && (argc >= 2 || ent.starttime >= 0))
	  {
	    procCache_[pid] = ent;
	  }
      }
    closedir (d);
    for (auto it = procCache_.begin (); it != procCache_.end ();)
      {
	it = (it->second.seenGen == scanGen_) ? std::next (it) : procCache_.erase (it);
      }

    /* Always inspect the active log F_GETLK holder first so multiple cub_server
     * instances sharing the same DB name are attributed accurately (and offline
     * copies with an unlocked _lgat never borrow another instance's PID). */
    np.logLockPid = -1;
    std::string lgPath;
    if (!DatabaseConfig::findPathInVinf (vinfPath, kActiveLogVolId, lgPath))
      {
	lgPath = activeLogPath;
      }
    struct stat lgSt{};
    bool haveLgStat = false;
    if (!lgPath.empty ())
      {
	const int fd = open (lgPath.c_str (), O_RDONLY);
	if (fd >= 0)
	  {
	    haveLgStat = (fstat (fd, &lgSt) == 0);
	    struct flock fl;
	    std::memset (&fl, 0, sizeof (fl));
	    fl.l_type = F_WRLCK;
	    fl.l_whence = SEEK_SET;
	    np.logLockPid = (fcntl (fd, F_GETLK, &fl) == 0) ? ((fl.l_type == F_UNLCK) ? 0 : fl.l_pid) : -1;
	    close (fd);
	  }
      }

    long long serverStarttime = -1;
    auto pickStart = [&] (pid_t pid) -> long long {
      for (const auto &c : serverCands)
	{
	  if (c.pid == pid)
	    {
	      return c.starttime;
	    }
	}
      return -1;
    };
    if (np.logLockPid > 0)
      {
	for (const auto &cand : serverCands)
	  {
	    if (cand.pid == np.logLockPid)
	      {
		np.serverPid = cand.pid;
		serverStarttime = cand.starttime;
		break;
	      }
	  }
      }
    else if (np.logLockPid == 0 && haveLgStat && !serverCands.empty ())
      {
	const bool sameFdKey = (lgSt.st_dev == lastFdLgDev_ && lgSt.st_ino == lastFdLgIno_
				&& serverCands == lastFdCands_);
	if (sameFdKey && lastFdMatchedPid_ > 0)
	  {
	    np.serverPid = lastFdMatchedPid_;
	    serverStarttime = pickStart (np.serverPid);
	  }
	else
	  {
	    bool sawFdDenied = false;
	    for (const auto &cand : serverCands)
	      {
		const FdMatchResult mr = processHoldsInode (cand.pid, lgSt.st_dev, lgSt.st_ino);
		if (mr == FdMatchResult::Matched)
		  {
		    np.serverPid = cand.pid;
		    serverStarttime = cand.starttime;
		    break;
		  }
		if (mr == FdMatchResult::Denied)
		  {
		    sawFdDenied = true;
		  }
	      }
	    if (np.serverPid == 0 && sawFdDenied)
	      {
		np.procRestricted = true;
	      }
	    lastFdLgDev_ = lgSt.st_dev;
	    lastFdLgIno_ = lgSt.st_ino;
	    lastFdCands_ = serverCands;
	    lastFdMatchedPid_ = sawFdDenied ? 0 : np.serverPid;
	  }
      }
    else if (np.logLockPid < 0 && !serverCands.empty ())
      {
	np.serverPid = serverCands[0].pid;
	serverStarttime = serverCands[0].starttime;
      }

    if (np.serverPid == 0 && geteuid () != 0 && (sawProcDenied || isProcHidePidRestricted ()))
      {
	np.procRestricted = true;
      }

    if (np.serverPid > 0)
      {
	np.serverElapsed = readProcessElapsed (np.serverPid);
	int maj = 0, min = 0;
	if (std::sscanf (dbRelease.c_str (), "%d.%d", &maj, &min) == 2 && (maj > 11 || (maj == 11 && min >= 1)))
	  {
	    /* Reuse /proc/net/unix result for 10 ticks when the same server PID is confirmed registered;
	     * always re-check every tick when unverified/not_registered so recovery completion is noticed quickly. */
	    if (np.serverPid == lastRegPid_ && serverStarttime >= 0 && serverStarttime == lastRegStarttime_
		&& lastRegResult_ == 1 && regAge_ < 9)
	      {
		regAge_++;
		np.serverRegistered = 1;
	      }
	    else
	      {
		np.serverRegistered = isServerRegistered (np.serverPid);
		lastRegPid_ = np.serverPid;
		lastRegStarttime_ = serverStarttime;
		lastRegResult_ = np.serverRegistered;
		regAge_ = 0;
	      }
	  }
	else
	  {
	    np.serverRegistered = -1;
	    lastRegPid_ = 0;
	    lastRegResult_ = 0;
	    regAge_ = 0;
	  }
      }
    else
      {
	lastRegPid_ = 0;
	lastRegResult_ = 0;
	regAge_ = 0;
      }
    snap_ = std::move (np);
  }

  std::string ProcessMonitor::serverStateDescription (int shutdownState) const
  {
    char out[320];
    char up[32] = "";
    if (snap_.serverElapsed >= 0)
      {
	std::snprintf (up, sizeof (up), ", up %lds", snap_.serverElapsed);
      }
    if (!snap_.scanned)
      {
	std::snprintf (out, sizeof (out), "unknown (/proc not readable)");
      }
    else if (snap_.procRestricted)
      {
	std::snprintf (out, sizeof (out), "unknown (/proc hidepid or permission restricted)");
      }
    else if (snap_.serverPid > 0 && snap_.serverRegistered == 1)
      {
	std::snprintf (out, sizeof (out), "running (cub_server pid %ld%s)",
		       static_cast<long> (snap_.serverPid), up);
      }
    else if (snap_.serverPid > 0 && snap_.serverRegistered == -1)
      {
	const char *lk = (snap_.logLockPid == snap_.serverPid) ? "it holds the active log lock"
			 : (snap_.logLockPid > 0)	       ? "the active log is locked by another pid"
			 : (snap_.logLockPid == 0)	       ? "the active log is not locked"
							       : "active log lock unverified";
	std::snprintf (out, sizeof (out),
		       "running, unverified (cub_server pid %ld%s; %s; registration with cub_master is unverified)",
		       static_cast<long> (snap_.serverPid), up, lk);
      }
    else if (snap_.serverPid > 0)
      {
	std::snprintf (out, sizeof (out),
		       "not registered with cub_master (recovering, or master not running) (cub_server pid %ld%s)",
		       static_cast<long> (snap_.serverPid), up);
      }
    else if (shutdownState == 0)
      {
	std::snprintf (out, sizeof (out),
		       "no cub_server for this database on this host - the log says it did not shut down cleanly:"
		       " restart recovery has not run (or it runs elsewhere)");
      }
    else
      {
	std::snprintf (out, sizeof (out), "no cub_server for this database on this host");
      }
    return out;
  }

  std::string ProcessMonitor::serverStateDetail (int shutdownState) const
  {
    if (!snap_.scanned)
      {
	return "/proc not readable";
      }
    if (snap_.procRestricted)
      {
	return "/proc hidepid or permission restricted";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == 1)
      {
	return "";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == -1)
      {
	return "registration with cub_master is unverified (<11.1 or /proc/net/unix unreadable)";
      }
    if (snap_.serverPid > 0)
      {
	return "not registered with cub_master (recovering, or master not running)";
      }
    if (shutdownState == 0)
      {
	return "not shut down cleanly: restart recovery has not run (or runs elsewhere)";
      }
    return "";
  }

  const char *ProcessMonitor::serverStateName () const noexcept
  {
    if (!snap_.scanned || snap_.procRestricted)
      {
	return "unknown";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == 1)
      {
	return "running";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == -1)
      {
	return "running_unverified";
      }
    if (snap_.serverPid > 0)
      {
	return "not_registered";
      }
    return "not_running";
  }

  bool ProcessMonitor::holdReason (std::string &reasonOut) const
  {
    char buf[160];
    if (!snap_.util.empty ())
      {
	if (snap_.utilElapsed >= 0)
	  {
	    const long m = snap_.utilElapsed / 60;
	    const long s = snap_.utilElapsed % 60;
	    std::snprintf (buf, sizeof (buf), "%s running (pid %ld, %ldm%02lds)",
			   snap_.util.c_str (), static_cast<long> (snap_.utilPid), m, s);
	  }
	else
	  {
	    std::snprintf (buf, sizeof (buf), "%s running (pid %ld)",
			   snap_.util.c_str (), static_cast<long> (snap_.utilPid));
	  }
	reasonOut = buf;
	return true;
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == 0)
      {
	if (snap_.serverElapsed >= 0)
	  {
	    std::snprintf (buf, sizeof (buf),
			   "cub_server not registered with cub_master (recovering, or master not running) (pid %ld, %lds)",
			   static_cast<long> (snap_.serverPid), snap_.serverElapsed);
	  }
	else
	  {
	    std::snprintf (buf, sizeof (buf),
			   "cub_server not registered with cub_master (recovering, or master not running) (pid %ld)",
			   static_cast<long> (snap_.serverPid));
	  }
	reasonOut = buf;
	return true;
      }
    reasonOut.clear ();
    return false;
  }
} // namespace cub_volmap
