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

#ifndef CUB_VOLMAP_MONITOR_DISK_IO_MONITOR_HPP_
#define CUB_VOLMAP_MONITOR_DISK_IO_MONITOR_HPP_

#include <atomic>
#include <ctime>
#include <string>
#include <sys/types.h>

namespace cub_volmap
{
  /* Samples block-device activity (/proc/diskstats), server I/O (/proc/<pid>/io),
   * and detects rotational media type (/sys/dev/block/.../queue/rotational). */
  class DiskIoMonitor
  {
    public:
      void begin (const std::string &vol0Path, pid_t serverPid);
      void sample (pid_t serverPid);
      void finishBatchWindow (pid_t serverPid);

      static bool resolveBlockDevice (const char *path, int &majorOut, int &minorOut);
      static int mediaRotational (const char *path);
      static const char *mediaNote (int rotational) noexcept;

      int state () const noexcept { return state_; } // 0 uninit, 1 active, -1 unavailable
      bool hasSample () const noexcept { return state_ == 1 && hasDelta_; }
      const std::string &deviceName () const noexcept { return dev_; }
      double utilPct () const noexcept { return utilPct_; }
      double queueDepth () const noexcept { return queue_; }
      double mbPerSec () const noexcept { return mbS_; }
      bool isBusy () const noexcept { return busy_.load (std::memory_order_relaxed); }
      bool hasServerIo () const noexcept { return srvOk_ == 1 && srvHasDelta_; }
      double serverMbPerSec () const noexcept { return srvMbS_; }

    private:
      void clearDiskMetrics () noexcept;
      void clearServerMetrics () noexcept;
      void updateBusyFlag () noexcept;
      void sampleServerIo (pid_t serverPid);
      static bool readDiskstatsRow (int majorN, int minorN, std::string &nameOut, unsigned long long &rdSect,
				    unsigned long long &wrSect, unsigned long long &ioTicks,
				    unsigned long long &inQueue, int &errOut);

      int state_ = 0;
      int majorN_ = 0;
      int minorN_ = 0;
      std::string dev_;
      struct timespec lastTime_{0, 0};
      unsigned long long ioTicks_ = 0;
      unsigned long long inQueue_ = 0;
      unsigned long long rdSect_ = 0;
      unsigned long long wrSect_ = 0;

      double utilPct_ = 0.0;
      double queue_ = 0.0;
      double mbS_ = 0.0;
      std::atomic<bool> busy_{false};

      int srvOk_ = -1;
      bool hasDelta_ = false;
      bool srvHasDelta_ = false;
      pid_t srvPid_ = 0;
      struct timespec srvLastTime_{0, 0};
      unsigned long long srvRd_ = 0;
      unsigned long long srvWr_ = 0;
      double srvMbS_ = 0.0;
      bool srvBusy_ = false;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_MONITOR_DISK_IO_MONITOR_HPP_
