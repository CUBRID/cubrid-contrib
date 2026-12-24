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

#ifndef CUB_VOLMAP_MONITOR_PROCESS_MONITOR_HPP_
#define CUB_VOLMAP_MONITOR_PROCESS_MONITOR_HPP_

#include <cstdint>
#include <ctime>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace cub_volmap
{
  struct ProcessSnapshot
  {
    bool scanned = false;
    bool procRestricted = false;
    pid_t serverPid = 0;
    int serverRegistered = 0; // 1 registered, 0 not, -1 not observable (<11.1)
    pid_t logLockPid = -1;    // holder of active log write lock, 0 nobody, -1 unchecked
    long serverElapsed = 0;
    std::string util;
    pid_t utilPid = 0;
    long utilElapsed = 0;
    time_t sampledAt = 0;
  };

  /* Reads /proc/<pid>/cmdline, /proc/<pid>/stat, /proc/net/unix, and active log fcntl F_GETLK
   * without ever contacting cub_server. Caches per-(pid, starttime) cmdline classifications to avoid
   * repeatedly touching target mm->mmap_lock across ticks. */
  class ProcessMonitor
  {
    public:
      void scan (const std::string &dbName, const std::string &vinfPath, const std::string &dbRelease,
		 const std::string &activeLogPath = "");

      const ProcessSnapshot &snapshot () const noexcept { return snap_; }

      std::string serverStateDescription (int shutdownState) const;
      std::string serverStateDetail (int shutdownState) const;
      const char *serverStateName () const noexcept;
      bool holdReason (std::string &reasonOut) const;

    private:
      struct CachedProcEntry
      {
	long long starttime = -1;
	bool isServerForDb = false;
	int utilIdx = -1;
	uint64_t seenGen = 0;
      };

      struct CandKey
      {
	pid_t pid = 0;
	long long starttime = -1;

	bool operator== (const CandKey &o) const noexcept { return pid == o.pid && starttime == o.starttime; }
      };

      static int readCmdline (pid_t pid, char *buf, size_t bufsz, char **argv, int maxargv, bool &deniedOut);
      static bool readProcStarttime (pid_t pid, long long &startOut, bool &deniedOut);
      static long readProcessElapsed (pid_t pid);
      static int isServerRegistered (pid_t pid);

      ProcessSnapshot snap_;
      std::string cachedDbName_;
      uint64_t scanGen_ = 0;
      std::unordered_map<pid_t, CachedProcEntry> procCache_;

      pid_t lastRegPid_ = 0;
      long long lastRegStarttime_ = -1;
      int lastRegResult_ = 0;
      unsigned regAge_ = 0;

      dev_t lastFdLgDev_ = 0;
      ino_t lastFdLgIno_ = 0;
      std::vector<CandKey> lastFdCands_;
      pid_t lastFdMatchedPid_ = 0;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_MONITOR_PROCESS_MONITOR_HPP_
