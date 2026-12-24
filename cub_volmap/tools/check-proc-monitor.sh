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
# check-proc-monitor.sh - verify per-utility value-option parsing (P1-10) and
#                         active log F_GETLK pid matching (P1-11) in ProcessMonitor.
#
# Usage: sh tools/check-proc-monitor.sh
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-procmon.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/sleeper.c" <<'EOF'
#include <unistd.h>
int main (void)
{
  sleep (30);
  return 0;
}
EOF
"$CC" -O1 "$TMP/sleeper.c" -o "$TMP/sleeper"

cat > "$TMP/lock_sleeper.c" <<'EOF'
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main (void)
{
  const char *target = getenv ("LOCK_TARGET");
  const char *ready = getenv ("LOCK_READY");
  const char *skipLock = getenv ("SKIP_LOCK");
  if (target != NULL)
    {
      int fd = open (target, O_RDWR | O_CREAT, 0644);
      if (fd < 0)
	{
	  return 2;
	}
      if (skipLock == NULL || strcmp (skipLock, "1") != 0)
	{
	  struct flock fl;
	  memset (&fl, 0, sizeof (fl));
	  fl.l_type = F_WRLCK;
	  fl.l_whence = SEEK_SET;
	  if (fcntl (fd, F_SETLK, &fl) != 0)
	    {
	      return 3;
	    }
	}
      if (ready != NULL)
	{
	  int rfd = open (ready, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	  if (rfd >= 0)
	    {
	      (void) !write (rfd, "1", 1);
	      close (rfd);
	    }
	}
    }
  sleep (30);
  return 0;
}
EOF
"$CC" -O1 "$TMP/lock_sleeper.c" -o "$TMP/lock_sleeper"

cat > "$TMP/test_procmon.cpp" <<'EOF'
#include "monitor/ProcessMonitor.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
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

static pid_t spawn (const char *sleeper, const std::vector<const char *> &args)
{
  pid_t pid = fork ();
  if (pid == 0)
    {
      execv (sleeper, const_cast<char *const *> (args.data ()));
      _exit (127);
    }
  std::this_thread::sleep_for (std::chrono::milliseconds (30));
  return pid;
}

static void reap (pid_t pid)
{
  if (pid > 0)
    {
      kill (pid, SIGKILL);
      (void) waitpid (pid, nullptr, 0);
    }
}

int main (int argc, char **argv)
{
  CHECK (argc >= 2);
  const char *sleeper = argv[1];

  struct Case
  {
    std::vector<const char *> cmd;
    const char *wantUtil;
  };
  const std::vector<Case> cases = {
    // Previously missed boolean flags (P1-10)
    {{"cubrid", "compactdb", "-d", "p10db_chk", nullptr}, "compactdb"},
    {{"cubrid", "restoredb", "-p", "p10db_chk", nullptr}, "restoredb"},
    {{"cubrid", "restoredb", "-u", "p10db_chk", nullptr}, "restoredb"},
    {{"cubrid", "loaddb", "-l", "p10db_chk", nullptr}, "loaddb"},
    {{"cubrid", "unloaddb", "-s", "p10db_chk", nullptr}, "unloaddb"},
    {{"cubrid", "unloaddb", "-d", "p10db_chk", nullptr}, "unloaddb"},
    // Value-option non-collision & positive matches
    {{"cubrid", "backupdb", "-D", "p10db_chk", "otherdb", nullptr}, ""},
    {{"cubrid", "backupdb", "-D", "/tmp/dir", "p10db_chk", nullptr}, "backupdb"},
    {{"cubrid", "loaddb", "-u", "p10db_chk", "otherdb", nullptr}, ""},
    {{"cubrid", "unloaddb", "--process", "4", "p10db_chk", nullptr}, "unloaddb"},
    {{"cubrid", "copydb", "-L", "p10db_chk", "src", "dst", nullptr}, ""},
    {{"cubrid", "compactdb", "--", "p10db_chk", nullptr}, "compactdb"},
  };

  for (const auto &tc : cases)
    {
      pid_t pid = spawn (sleeper, tc.cmd);
      ProcessMonitor pm;
      pm.scan ("p10db_chk", "", "11.5.0", "");
      const std::string got = pm.snapshot ().util;
      reap (pid);
      if (got != tc.wantUtil)
	{
	  std::fprintf (stderr, "FAIL %s %s %s: got='%s' want='%s'\n",
			tc.cmd[1], tc.cmd[2], tc.cmd[3] ? tc.cmd[3] : "", got.c_str (), tc.wantUtil);
	  return 1;
	}
    }
  std::printf ("  ok  P1-10 per-utility value-option cases (%zu/%zu)\n", cases.size (), cases.size ());

  // P1-11: two same-name cub_server processes holding F_WRLCK on separate _lgat files
  // (path passed via env var so /proc/<pid>/cmdline is strictly {"cub_server", "p11db_chk"}).
  if (argc >= 4)
    {
      const char *lockSleeper = argv[2];
      const std::string baseDir = argv[3];
      const std::string dirA = baseDir + "/a", dirB = baseDir + "/b", dirC = baseDir + "/c";
      mkdir (dirA.c_str (), 0755);
      mkdir (dirB.c_str (), 0755);
      mkdir (dirC.c_str (), 0755);
      const std::string lgA = dirA + "/p11db_chk_lgat";
      const std::string lgB = dirB + "/p11db_chk_lgat";
      const std::string lgC = dirC + "/p11db_chk_lgat";
      const std::string lgMissing = baseDir + "/missing/p11db_chk_lgat";
      const std::string readyA = baseDir + "/readyA", readyB = baseDir + "/readyB";
      {
	FILE *fp = std::fopen (lgC.c_str (), "w");
	CHECK (fp != nullptr);
	std::fprintf (fp, "unlocked");
	std::fclose (fp);
      }

      auto spawnLocker = [&] (const std::string &target, const std::string &ready) -> pid_t {
	pid_t pid = fork ();
	if (pid == 0)
	  {
	    setenv ("LOCK_TARGET", target.c_str (), 1);
	    setenv ("LOCK_READY", ready.c_str (), 1);
	    const char *av[] = {"cub_server", "p11db_chk", nullptr};
	    execv (lockSleeper, const_cast<char *const *> (av));
	    _exit (127);
	  }
	for (int i = 0; i < 100; i++)
	  {
	    if (access (ready.c_str (), F_OK) == 0)
	      {
		break;
	      }
	    std::this_thread::sleep_for (std::chrono::milliseconds (10));
	  }
	return pid;
      };

      const pid_t pidA = spawnLocker (lgA, readyA);
      const pid_t pidB = spawnLocker (lgB, readyB);
      CHECK (access (readyA.c_str (), F_OK) == 0 && access (readyB.c_str (), F_OK) == 0);

      ProcessMonitor pmA, pmB, pmC, pmD, pmUnv;
      pmA.scan ("p11db_chk", "", "11.5.0", lgA);
      pmB.scan ("p11db_chk", "", "11.5.0", lgB);
      pmC.scan ("p11db_chk", "", "11.5.0", lgC);
      pmD.scan ("p11db_chk", "", "11.5.0", lgMissing);
      pmUnv.scan ("p11db_chk", "", "10.2.0", lgA);

      reap (pidA);
      reap (pidB);

      CHECK (pmA.snapshot ().logLockPid == pidA && pmA.snapshot ().serverPid == pidA);
      CHECK (std::strcmp (pmA.serverStateName (), "not_registered") == 0
	     && !pmA.serverStateDetail (1).empty ());
      CHECK (pmB.snapshot ().logLockPid == pidB && pmB.snapshot ().serverPid == pidB);
      CHECK (std::strcmp (pmB.serverStateName (), "not_registered") == 0);
      CHECK (pmUnv.snapshot ().serverPid == pidA
	     && std::strcmp (pmUnv.serverStateName (), "running_unverified") == 0
	     && !pmUnv.serverStateDetail (1).empty ());
      CHECK (pmC.snapshot ().logLockPid == 0 && pmC.snapshot ().serverPid == 0
	     && std::strcmp (pmC.serverStateName (), "not_running") == 0
	     && pmC.serverStateDetail (1).empty ()
	     && !pmC.serverStateDetail (0).empty ());
      CHECK (pmD.snapshot ().logLockPid == -1
	     && (pmD.snapshot ().serverPid == pidA || pmD.snapshot ().serverPid == pidB));
      std::printf ("  ok  P1-11 F_GETLK matched exact cub_server pid (A=%ld, B=%ld), states not_registered/running_unverified/not_running verified\n",
		   static_cast<long> (pidA), static_cast<long> (pidB));

      // Synthetic file_lock=no case: server holds _lgat open without fcntl lock.
      const std::string dirN = baseDir + "/nolock";
      mkdir (dirN.c_str (), 0755);
      const std::string lgN = dirN + "/p11db_chk_lgat";
      const std::string readyN = baseDir + "/readyN";
      const pid_t pidN = fork ();
      if (pidN == 0)
	{
	  setenv ("LOCK_TARGET", lgN.c_str (), 1);
	  setenv ("LOCK_READY", readyN.c_str (), 1);
	  setenv ("SKIP_LOCK", "1", 1);
	  const char *av[] = {"cub_server", "p11db_chk", nullptr};
	  execv (lockSleeper, const_cast<char *const *> (av));
	  _exit (127);
	}
      for (int i = 0; i < 100; i++)
	{
	  if (access (readyN.c_str (), F_OK) == 0)
	    {
	      break;
	    }
	  std::this_thread::sleep_for (std::chrono::milliseconds (10));
	}
      CHECK (access (readyN.c_str (), F_OK) == 0);
      ProcessMonitor pmN, pmNOff;
      pmN.scan ("p11db_chk", "", "11.5.0", lgN);
      pmNOff.scan ("p11db_chk", "", "11.5.0", lgC);
      reap (pidN);
      CHECK (pmN.snapshot ().logLockPid == 0 && pmN.snapshot ().serverPid == pidN);
      CHECK (pmNOff.snapshot ().logLockPid == 0 && pmNOff.snapshot ().serverPid == 0
	     && std::strcmp (pmNOff.serverStateName (), "not_running") == 0);
      std::printf ("  ok  synthetic file_lock=no matched open _lgat inode (pid=%ld); offline copy stayed not_running\n",
		   static_cast<long> (pidN));
    }
  return 0;
}
EOF

eval "$(sh "$ROOT/tools/build_standalone.sh" --print-env)"
eval "set -- $VOLMAP_CXXFLAGS_Q $VOLMAP_INC_Q"
"$VOLMAP_CXX" "$@" \
  "$TMP/test_procmon.cpp" \
  "$ROOT"/src/core/DatabaseConfig.cpp "$ROOT"/src/core/FormatUtil.cpp \
  "$ROOT"/src/storage/VolumeLayout.cpp "$ROOT"/src/monitor/ProcessMonitor.cpp \
  -o "$TMP/test_procmon"

"$TMP/test_procmon" "$TMP/sleeper" "$TMP/lock_sleeper" "$TMP"

# Real cub_server file_lock=no verification (3 cases: live server, offline copy, unprivileged user).
CUBRID_HOME=${CUBRID:-/root/CUBRID}
VOLMAP_BIN=${BIN:-$ROOT/cub_volmap}
if [ -x "$CUBRID_HOME/bin/cubrid" ] && [ -x "$CUBRID_HOME/bin/cub_server" ] && [ -x "$VOLMAP_BIN" ]; then
  RTMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-procmon-real.XXXXXX")
  SRV_PID=""
  cleanup_real() {
    CUBRID="$RTMP/env" \
      LD_LIBRARY_PATH="$CUBRID_HOME/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
      CUBRID_DATABASES="$RTMP/env" \
      "$CUBRID_HOME/bin/cubrid" server stop pmrealdb >/dev/null 2>&1 || true
    CUBRID="$RTMP/env" \
      LD_LIBRARY_PATH="$CUBRID_HOME/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
      CUBRID_DATABASES="$RTMP/env" \
      "$CUBRID_HOME/bin/cubrid" master stop >/dev/null 2>&1 || true
    for envf in /proc/[0-9]*/environ; do
      p="${envf#/proc/}"
      p="${p%/environ}"
      if [ -r "$envf" ] && tr '\0' '\n' < "$envf" 2>/dev/null | grep -qx "CUBRID=$RTMP/env"; then
        kill -TERM "$p" 2>/dev/null || true
      fi
    done
    rm -rf "$RTMP"
  }
  trap 'cleanup_real; rm -rf "$TMP"' EXIT

  mkdir -p "$RTMP/env/conf" "$RTMP/env/var/CUBRID_SOCK" "$RTMP/env/log/server" "$RTMP/env/tmp" "$RTMP/db" "$RTMP/offline"
  chmod 1777 "$RTMP/env/tmp"
  for item in bin lib share msg vm; do
    [ -e "$CUBRID_HOME/$item" ] && ln -s "$CUBRID_HOME/$item" "$RTMP/env/$item"
  done
  FREE_PORT=$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
)
  cat > "$RTMP/env/conf/cubrid.conf" <<CONF
[service]
service=server
[common]
cubrid_port_id=$FREE_PORT
file_lock=no
data_buffer_size=32M
log_buffer_size=16M
CONF
  touch "$RTMP/env/databases.txt"
  chmod 0755 "$RTMP" "$RTMP/db" "$RTMP/offline"
  cp "$VOLMAP_BIN" "$RTMP/cub_volmap"
  chmod 0755 "$RTMP/cub_volmap"

  (
    cd "$RTMP/db"
    CUBRID="$RTMP/env" \
      LD_LIBRARY_PATH="$CUBRID_HOME/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
      CUBRID_DATABASES="$RTMP/env" \
      "$CUBRID_HOME/bin/cubrid" createdb --db-volume-size=20M --log-volume-size=20M -F "$RTMP/db" -L "$RTMP/db" pmrealdb en_US.utf8 </dev/null >/dev/null 2>&1
  )
  cp -a "$RTMP/db"/* "$RTMP/offline/"
  python3 - "$RTMP/offline/pmrealdb_vinf" "$RTMP/db" "$RTMP/offline" <<'PY'
import sys
p, src, dst = sys.argv[1], sys.argv[2], sys.argv[3]
txt = open(p).read().replace(src, dst)
open(p, "w").write(txt)
PY
  find "$RTMP/db" "$RTMP/offline" -type d -exec chmod 0755 {} +
  find "$RTMP/db" "$RTMP/offline" -type f -exec chmod 0644 {} +

  CUBRID="$RTMP/env" \
    LD_LIBRARY_PATH="$CUBRID_HOME/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    CUBRID_DATABASES="$RTMP/env" \
    timeout 30 "$CUBRID_HOME/bin/cubrid" server start pmrealdb </dev/null >"$RTMP/start.log" 2>&1 || {
      cat "$RTMP/start.log" >&2
      exit 1
    }

  for envf in /proc/[0-9]*/environ; do
    p="${envf#/proc/}"
    p="${p%/environ}"
    if [ -r "$envf" ] && tr '\0' '\n' < "$envf" 2>/dev/null | grep -qx "CUBRID=$RTMP/env"; then
      cmd=$(tr '\0' ' ' < "/proc/$p/cmdline" 2>/dev/null || true)
      case "$cmd" in
        *cub_server\ pmrealdb*) SRV_PID="$p"; break ;;
      esac
    fi
  done
  if [ -z "$SRV_PID" ]; then
    echo "FAIL: could not locate started cub_server pmrealdb PID" >&2
    exit 1
  fi

  "$RTMP/cub_volmap" --format=json "$RTMP/db/pmrealdb_vinf" > "$RTMP/live.json"
  "$RTMP/cub_volmap" --format=json "$RTMP/offline/pmrealdb_vinf" > "$RTMP/off.json"
  python3 - "$SRV_PID" "$RTMP/live.json" "$RTMP/off.json" <<'PY'
import json, sys
pid, live_p, off_p = int(sys.argv[1]), sys.argv[2], sys.argv[3]
live = json.load(open(live_p))["server"]
off = json.load(open(off_p))["server"]
assert live["log_lock_pid"] == 0, f"expected file_lock=no log_lock_pid=0, got {live}"
assert live["pid"] == pid, f"expected live server pid={pid}, got {live}"
assert live["registered"] is True, f"expected live server registered=True, got {live}"
assert live["state"] == "running", f"expected live server state=='running', got {live}"
assert live["state_detail"] is None, f"expected live state_detail=None, got {live}"
assert off["log_lock_pid"] == 0 and off["pid"] == 0 and off["state"] == "not_running", f"offline copy mismatch: {off}"
assert "state_detail" in off, f"offline missing state_detail: {off}"
print(f"  ok  real registered file_lock=no cub_server pid={pid} state={live['state']} state_detail=null registered=True log_lock_pid=0; offline copy state=not_running")
PY

  if [ "$(id -u)" -eq 0 ] && id cubrid >/dev/null 2>&1; then
    su -s /bin/sh cubrid -c "'$RTMP/cub_volmap' --format=json '$RTMP/db/pmrealdb_vinf'" > "$RTMP/unpriv.json"
    python3 - "$RTMP/unpriv.json" <<'PY'
import json, sys
u = json.load(open(sys.argv[1]))["server"]
assert u["log_lock_pid"] == 0 and u["pid"] == 0 and u["state"] == "unknown", f"unprivileged check failed: {u}"
assert u.get("state_detail"), f"expected non-empty state_detail for unknown: {u}"
print(f"  ok  unprivileged cubrid user on root file_lock=no server: state={u['state']} state_detail={u['state_detail']!r} log_lock_pid=0 pid=0")
PY
  else
    echo "  SKIP  unprivileged cubrid check (not running as root or cubrid user missing)"
  fi

  cleanup_real
  SRV_PID=""
  trap 'rm -rf "$TMP"' EXIT
else
  echo "  SKIP  real file_lock=no cub_server check (CUBRID or cub_volmap binary missing)"
fi
echo "-> PASS"
