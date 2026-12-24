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

#include "monitor/DiskIoMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    void unescapeMountinfo (char *s) noexcept
    {
      if (s == nullptr)
	{
	  return;
	}
      char *dst = s;
      for (size_t i = 0; s[i] != '\0';)
	{
	  if (s[i] == '\\' && s[i + 1] >= '0' && s[i + 1] <= '7' && s[i + 2] >= '0' && s[i + 2] <= '7'
	      && s[i + 3] >= '0' && s[i + 3] <= '7')
	    {
	      const int ch = ((s[i + 1] - '0') << 6) | ((s[i + 2] - '0') << 3) | (s[i + 3] - '0');
	      *dst++ = static_cast<char> (ch);
	      i += 4;
	    }
	  else
	    {
	      *dst++ = s[i++];
	    }
	}
      *dst = '\0';
    }
  } // namespace

  bool DiskIoMonitor::resolveBlockDevice (const char *path, int &majorOut, int &minorOut)
  {
    struct stat st;
    if (path == nullptr || stat (path, &st) != 0)
      {
	return false;
      }
    majorOut = static_cast<int> (major (st.st_dev));
    minorOut = static_cast<int> (minor (st.st_dev));
    char sys[256];
    std::snprintf (sys, sizeof (sys), "/sys/dev/block/%d:%d", majorOut, minorOut);
    if (access (sys, F_OK) == 0)
      {
	return true;
      }

    char canon[PATH_MAX];
    const char *matchPath = (realpath (path, canon) != nullptr) ? canon : path;

    FILE *mi = std::fopen ("/proc/self/mountinfo", "r");
    if (mi == nullptr)
      {
	return false;
      }
    char line[4096], best[256] = "";
    size_t bestlen = 0;
    while (std::fgets (line, sizeof (line), mi) != nullptr)
      {
	char mp[1024], src[256];
	int maj = -1, min = -1;
	char *sep = std::strstr (line, " - ");
	if (sep == nullptr || std::sscanf (line, "%*d %*d %d:%d %*s %1023s", &maj, &min, mp) != 3)
	  {
	    continue;
	  }
	if (std::sscanf (sep, " - %*s %255s", src) != 1)
	  {
	    continue;
	  }
	unescapeMountinfo (mp);
	unescapeMountinfo (src);
	if (mp[0] == '\0')
	  {
	    continue;
	  }
	const size_t l = std::strlen (mp);
	if (l >= bestlen && std::strncmp (matchPath, mp, l) == 0
	    && (mp[l - 1] == '/' || matchPath[l] == '/' || matchPath[l] == '\0'))
	  {
	    bestlen = l;
	    if (src[0] == '/')
	      {
		std::snprintf (best, sizeof (best), "%s", src);
	      }
	    else
	      {
		best[0] = '\0';
	      }
	  }
      }
    std::fclose (mi);

    if (best[0] != '\0' && stat (best, &st) == 0 && S_ISBLK (st.st_mode))
      {
	majorOut = static_cast<int> (major (st.st_rdev));
	minorOut = static_cast<int> (minor (st.st_rdev));
	return true;
      }
    return false;
  }

  int DiskIoMonitor::mediaRotational (const char *path)
  {
    int maj = -1, min = -1;
    if (!resolveBlockDevice (path, maj, min))
      {
	return -1;
      }
    char sys[256];
    std::snprintf (sys, sizeof (sys), "/sys/dev/block/%d:%d/queue/rotational", maj, min);
    FILE *f = std::fopen (sys, "r");
    if (f == nullptr)
      {
	std::snprintf (sys, sizeof (sys), "/sys/dev/block/%d:%d/../queue/rotational", maj, min);
	f = std::fopen (sys, "r");
      }
    int rot = -1;
    if (f != nullptr)
      {
	if (std::fscanf (f, "%d", &rot) != 1)
	  {
	    rot = -1;
	  }
	std::fclose (f);
      }
    return rot;
  }

  const char *DiskIoMonitor::mediaNote (int rot) noexcept
  {
    if (rot == 1)
      {
	return "rotational media: extra seeks are costly";
      }
    if (rot == 0)
      {
	return "non-rotational media: significant only for low queue-depth access";
      }
    return "media type unknown";
  }

  void DiskIoMonitor::clearDiskMetrics () noexcept
  {
    hasDelta_ = false;
    lastTime_ = {0, 0};
    utilPct_ = 0.0;
    queue_ = 0.0;
    mbS_ = 0.0;
    updateBusyFlag ();
  }

  void DiskIoMonitor::clearServerMetrics () noexcept
  {
    srvOk_ = 0;
    srvHasDelta_ = false;
    srvLastTime_ = {0, 0};
    srvPid_ = 0;
    srvRd_ = 0;
    srvWr_ = 0;
    srvMbS_ = 0.0;
    srvBusy_ = false;
    updateBusyFlag ();
  }

  void DiskIoMonitor::updateBusyFlag () noexcept
  {
    /* Prefer server I/O (/proc/<pid>/io) so cub_volmap's own reads never self-trigger busy.
     * Fall back to device util% only when a server PID is known but /proc/<pid>/io is unreadable. */
    bool isBusyNow = false;
    if (srvOk_ == 1)
      {
	isBusyNow = srvBusy_;
      }
    else if (srvPid_ > 0 && state_ == 1 && hasDelta_)
      {
	isBusyNow = (utilPct_ >= kIoBusyPct);
      }
    busy_.store (isBusyNow, std::memory_order_relaxed);
  }

  bool DiskIoMonitor::readDiskstatsRow (int majorN, int minorN, std::string &nameOut, unsigned long long &rdSect,
					unsigned long long &wrSect, unsigned long long &ioTicks,
					unsigned long long &inQueue, int &errOut)
  {
    errOut = 0;
    FILE *f = std::fopen ("/proc/diskstats", "r");
    if (f == nullptr)
      {
	errOut = errno ? errno : EIO;
	return false;
      }
    char line[512];
    bool found = false;
    while (!found && std::fgets (line, sizeof (line), f) != nullptr)
      {
	int maj = 0, min = 0;
	unsigned long long v[11];
	char nm[32];
	if (std::sscanf (line, "%d %d %31s %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
			 &maj, &min, nm, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10])
	    != 14)
	  {
	    continue;
	  }
	if (maj == majorN && min == minorN)
	  {
	    nameOut = nm;
	    rdSect = v[2];
	    wrSect = v[6];
	    ioTicks = v[9];
	    inQueue = v[10];
	    found = true;
	  }
      }
    std::fclose (f);
    if (!found)
      {
	errOut = ENOENT;
      }
    return found;
  }

  void DiskIoMonitor::begin (const std::string &vol0Path, pid_t serverPid)
  {
    state_ = 0;
    clearDiskMetrics ();
    clearServerMetrics ();
    srvOk_ = -1;

    if (vol0Path.empty () || !resolveBlockDevice (vol0Path.c_str (), majorN_, minorN_))
      {
	state_ = -1;
	sampleServerIo (serverPid);
	return;
      }
    state_ = 1;
    sample (serverPid);
  }

  void DiskIoMonitor::sampleServerIo (pid_t serverPid)
  {
    if (serverPid <= 0)
      {
	clearServerMetrics ();
	return;
      }
    if (serverPid != srvPid_)
      {
	srvOk_ = 0;
	srvHasDelta_ = false;
	srvLastTime_ = {0, 0};
	srvPid_ = serverPid;
	srvMbS_ = 0.0;
	srvBusy_ = false;
	updateBusyFlag ();
      }

    struct timespec now;
    clock_gettime (CLOCK_MONOTONIC, &now);
    double ms = 0.0;
    if (srvLastTime_.tv_sec != 0)
      {
	ms = (now.tv_sec - srvLastTime_.tv_sec) * 1000.0 + (now.tv_nsec - srvLastTime_.tv_nsec) / 1e6;
	if (ms < 50.0)
	  {
	    return;
	  }
      }

    char path[64], line[128];
    std::snprintf (path, sizeof (path), "/proc/%ld/io", static_cast<long> (serverPid));
    FILE *f = std::fopen (path, "r");
    unsigned long long srd = 0, swr = 0;
    int got = 0;
    if (f != nullptr)
      {
	while (std::fgets (line, sizeof (line), f) != nullptr)
	  {
	    got += (std::sscanf (line, "read_bytes: %llu", &srd) == 1) ? 1 : 0;
	    got += (std::sscanf (line, "write_bytes: %llu", &swr) == 1) ? 1 : 0;
	  }
	std::fclose (f);
      }
    if (got == 2)
      {
	if (srvOk_ == 1 && ms >= 50.0)
	  {
	    const unsigned long long dsrd = (srd >= srvRd_) ? (srd - srvRd_) : 0ULL;
	    const unsigned long long dswr = (swr >= srvWr_) ? (swr - srvWr_) : 0ULL;
	    srvMbS_ = (static_cast<double> (dsrd) + static_cast<double> (dswr)) / (ms / 1000.0) / 1e6;
	    srvHasDelta_ = true;
	    srvBusy_ = (srvMbS_ >= kServerIoBusyMbS);
	  }
	srvRd_ = srd;
	srvWr_ = swr;
	srvLastTime_ = now;
	srvOk_ = 1;
	updateBusyFlag ();
      }
    else
      {
	srvOk_ = 0;
	srvHasDelta_ = false;
	srvLastTime_ = {0, 0};
	srvMbS_ = 0.0;
	srvBusy_ = false;
	updateBusyFlag ();
      }
  }

  void DiskIoMonitor::sample (pid_t serverPid)
  {
    if (state_ == 1)
      {
	unsigned long long rd = 0, wr = 0, ticks = 0, q = 0;
	int readErr = 0;
	if (!readDiskstatsRow (majorN_, minorN_, dev_, rd, wr, ticks, q, readErr))
	  {
	    clearDiskMetrics ();
	    const bool transient = (readErr == EINTR || readErr == EMFILE || readErr == ENFILE
				    || readErr == ENOMEM || readErr == EAGAIN);
	    if (!transient)
	      {
		state_ = -1;
	      }
	  }
	else
	  {
	    struct timespec now;
	    clock_gettime (CLOCK_MONOTONIC, &now);
	    double ms = 0.0;
	    bool accept = true;
	    if (lastTime_.tv_sec != 0)
	      {
		ms = (now.tv_sec - lastTime_.tv_sec) * 1000.0 + (now.tv_nsec - lastTime_.tv_nsec) / 1e6;
		if (ms >= 50.0)
		  {
		    hasDelta_ = true;
		    utilPct_ = 100.0 * static_cast<double> (static_cast<UINT32> (ticks - ioTicks_)) / ms;
		    if (utilPct_ > 100.0)
		      {
			utilPct_ = 100.0;
		      }
		    queue_ = static_cast<double> (static_cast<UINT32> (q - inQueue_)) / ms;
		    const unsigned long long drd = (rd >= rdSect_) ? (rd - rdSect_) : 0ULL;
		    const unsigned long long dwr = (wr >= wrSect_) ? (wr - wrSect_) : 0ULL;
		    mbS_ = (static_cast<double> (drd) + static_cast<double> (dwr)) * 512.0 / (ms / 1000.0) / 1e6;
		    updateBusyFlag ();
		  }
		else
		  {
		    accept = false;
		  }
	      }
	    if (accept)
	      {
		lastTime_ = now;
		ioTicks_ = ticks;
		inQueue_ = q;
		rdSect_ = rd;
		wrSect_ = wr;
	      }
	  }
      }

    /* Sample /proc/<pid>/io independently so overlayfs / missing diskstats still reports server I/O. */
    sampleServerIo (serverPid);
  }

  void DiskIoMonitor::finishBatchWindow (pid_t serverPid)
  {
    const bool hasDiskBase = (state_ == 1 && lastTime_.tv_sec != 0);
    const bool hasSrvBase = (srvOk_ == 1 && srvLastTime_.tv_sec != 0);
    if (!hasDiskBase && !hasSrvBase)
      {
	return;
      }
    if (utilPct_ > 0.0 || mbS_ > 0.0 || srvMbS_ > 0.0)
      {
	sample (serverPid);
	return;
      }
    const struct timespec ref = hasDiskBase ? lastTime_ : srvLastTime_;
    struct timespec now;
    clock_gettime (CLOCK_MONOTONIC, &now);
    const double ms = (now.tv_sec - ref.tv_sec) * 1000.0 + (now.tv_nsec - ref.tv_nsec) / 1e6;
    if (ms < 200.0)
      {
	struct timespec ts;
	ts.tv_sec = 0;
	ts.tv_nsec = static_cast<long> ((200.0 - ms) * 1e6);
	while (nanosleep (&ts, &ts) != 0 && errno == EINTR)
	  {
	  }
      }
    sample (serverPid);
  }
} // namespace cub_volmap
