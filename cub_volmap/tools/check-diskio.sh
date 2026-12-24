#!/bin/sh
#
# Copyright 2016 CUBRID Corporation
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
#
# check-diskio.sh - verify DiskIoMonitor clears stale metrics/busy on
#                   /proc/diskstats error and retries transient fopen failures (P1-12).
#
# Usage: sh tools/check-diskio.sh
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-diskio.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/test_diskio.cpp" <<'EOF'
#include "monitor/DiskIoMonitor.hpp"

#include <cstdio>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(c)                                                                               \
  do                                                                                           \
    {                                                                                          \
      if (!(c))                                                                                \
	{                                                                                      \
	  std::fprintf (stderr, "CHECK FAILED line %d: %s\n", __LINE__, #c);                   \
	  return 1;                                                                            \
	}                                                                                      \
    }                                                                                          \
  while (0)

int main ()
{
  // 1. Permanent failure on nonexistent path resets metrics and sets state=-1.
  {
    DiskIoMonitor dm;
    dm.begin ("/nonexistent_volmap_path_xyz", 0);
    CHECK (dm.state () == -1);
    CHECK (!dm.hasSample ());
    CHECK (!dm.isBusy ());
    CHECK (dm.utilPct () == 0.0 && dm.mbPerSec () == 0.0);
    std::printf ("  ok  permanent begin() failure clears metrics and sets state=-1\n");
  }

  // 2. Find a real block-backed mount path to test EMFILE transient failure & recovery.
  const char *cands[] = {"/data", "/", "/tmp", nullptr};
  const char *realPath = nullptr;
  DiskIoMonitor dm;
  for (int i = 0; cands[i] != nullptr; i++)
    {
      dm.begin (cands[i], 0);
      if (dm.state () == 1)
	{
	  realPath = cands[i];
	  break;
	}
    }
  if (realPath == nullptr)
    {
      std::printf ("  SKIP  no real block-backed mount found for EMFILE recovery check\n");
      return 0;
    }

  usleep (60000);
  dm.sample (0);
  CHECK (dm.state () == 1 && dm.hasSample ());

  struct rlimit orig{}, low{};
  CHECK (getrlimit (RLIMIT_NOFILE, &orig) == 0);
  low.rlim_cur = 32;
  low.rlim_max = orig.rlim_max;
  CHECK (setrlimit (RLIMIT_NOFILE, &low) == 0);

  std::vector<int> fds;
  for (int i = 0; i < 64; i++)
    {
      int fd = open ("/dev/null", O_RDONLY);
      if (fd < 0)
	{
	  break;
	}
      fds.push_back (fd);
    }

  dm.sample (0); // fopen("/proc/diskstats") hits EMFILE -> clears metrics, keeps state=1
  const int stateAfterEmfile = dm.state ();
  const bool sampleAfterEmfile = dm.hasSample ();
  const bool busyAfterEmfile = dm.isBusy ();
  const double utilAfterEmfile = dm.utilPct ();
  const double mbAfterEmfile = dm.mbPerSec ();

  for (int fd : fds)
    {
      close (fd);
    }
  CHECK (setrlimit (RLIMIT_NOFILE, &orig) == 0);

  CHECK (stateAfterEmfile == 1);
  CHECK (!sampleAfterEmfile);
  CHECK (!busyAfterEmfile);
  CHECK (utilAfterEmfile == 0.0 && mbAfterEmfile == 0.0);

  // Re-baseline and confirm full recovery after FDs are freed.
  dm.sample (0);
  CHECK (dm.state () == 1 && !dm.hasSample ());
  usleep (60000);
  dm.sample (0);
  CHECK (dm.state () == 1 && dm.hasSample ());
  std::printf ("  ok  EMFILE on %s (%s): cleared metrics, kept state=1, recovered delta sample\n",
	       realPath, dm.deviceName ().c_str ());

  // 3. PID change resets server I/O delta flag so the first tick does not report a fake 0.0 MB/s.
  if (FILE *iof = std::fopen ("/proc/self/io", "r"))
    {
      std::fclose (iof);
      int pfd[2];
      CHECK (pipe (pfd) == 0);
      const pid_t childPid = fork ();
      CHECK (childPid >= 0);
      if (childPid == 0)
	{
	  close (pfd[1]);
	  char buf = 0;
	  while (read (pfd[0], &buf, 1) > 0)
	    {
	    }
	  close (pfd[0]);
	  _exit (0);
	}
      close (pfd[0]);

      DiskIoMonitor dm2;
      dm2.begin (realPath, getpid ());
      const bool b0 = dm2.hasServerIo ();
      usleep (60000);
      dm2.sample (getpid ());
      const bool b1 = dm2.hasServerIo ();
      usleep (60000);
      dm2.sample (childPid);
      const bool b2 = dm2.hasServerIo ();
      usleep (60000);
      dm2.sample (childPid);
      const bool b3 = dm2.hasServerIo ();
      usleep (60000);
      dm2.sample (0);
      const bool b4 = dm2.hasServerIo ();

      close (pfd[1]);
      int st = 0;
      (void) waitpid (childPid, &st, 0);

      CHECK (!b0);
      CHECK (b1);
      CHECK (!b2);
      CHECK (b3);
      CHECK (!b4);
      std::printf ("  ok  PID change clears srvHasDelta_ on first tick, recovers on second tick\n");
    }
  else
    {
      std::printf ("  SKIP  /proc/self/io unreadable for PID-change check\n");
    }

  // 4. Overlayfs / missing block device (state == -1): server /proc/<pid>/io is still sampled independently.
  if (FILE *iof = std::fopen ("/proc/self/io", "r"))
    {
      std::fclose (iof);
      DiskIoMonitor dm3;
      dm3.begin ("/nonexistent_overlay_path_volmap_test", getpid ());
      CHECK (dm3.state () == -1);
      CHECK (!dm3.hasSample ());
      CHECK (!dm3.hasServerIo ());
      usleep (60000);
      dm3.sample (getpid ());
      CHECK (dm3.state () == -1);
      CHECK (!dm3.hasSample ());
      CHECK (dm3.hasServerIo ());
      usleep (60000);
      dm3.sample (0);
      CHECK (!dm3.hasServerIo ());
      std::printf ("  ok  overlayfs/unavailable device (state=-1): /proc/<pid>/io sampled independently\n");
    }
  else
    {
      std::printf ("  SKIP  /proc/self/io unreadable for overlayfs server I/O check\n");
    }
  return 0;
}
EOF

eval "$(sh "$ROOT/tools/build_standalone.sh" --print-env)"
eval "set -- $VOLMAP_CXXFLAGS_Q $VOLMAP_INC_Q"
"$VOLMAP_CXX" "$@" \
  "$TMP/test_diskio.cpp" "$ROOT"/src/monitor/DiskIoMonitor.cpp \
  -o "$TMP/test_diskio"

"$TMP/test_diskio"
echo "-> PASS"
