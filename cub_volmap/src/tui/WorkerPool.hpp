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

#ifndef CUB_VOLMAP_TUI_WORKER_POOL_HPP_
#define CUB_VOLMAP_TUI_WORKER_POOL_HPP_

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "core/IoThrottle.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/VolumeRepository.hpp"

namespace cub_volmap
{
  /* Discrete completion/error notices published by Worker A to the UI loop. */
  enum class WorkerNotice
  {
    None = 0,
    RefreshDone,
    RefreshFailed,
    RefreshIoFailed,
    ScanFailed
  };

  /* 3-thread interactive engine:
   *   - Worker A (batch lane): progressive scan slices, shadow-buffer incremental refresh, residency
   *   - Worker B (low-latency lane): 1MB sector page-cache warm-up (queue depth 1)
   *   - Self-pipe notifies UI's poll() loop
   *   - Frame-boundary publish interlock (uiReading) & rescan barrier (listFrozen). */
  class WorkerPool
  {
    public:
      WorkerPool (VolumeRepository &vols, FileDiscovery &discovery, const DiskIoMonitor &io,
		  std::atomic<bool> &holdFlag, std::atomic<unsigned> &refreshGen,
		  int ioLimitMbS = kDefaultIoLimitMbS);
      ~WorkerPool ();

      WorkerPool (const WorkerPool &) = delete;
      WorkerPool &operator= (const WorkerPool &) = delete;

      bool start ();
      void stop ();
      bool isStarted () const noexcept { return started_; }
      int wakeupReadFd () const noexcept { return pipeRd_; }
      void drainWakeups ();

      /* UI frame-boundary interlock: Worker A commits shadow swap only while uiReading == 0. */
      void beginUiRead ();
      void endUiRead ();
      void noteUiFrameCompleted () noexcept { uiFrames_.fetch_add (1, std::memory_order_relaxed); }

      void noteKeypress () noexcept;

      /* Worker A requests. */
      void requestRefresh (int residencyVolIdx = -1);
      void requestResidency (int volIdx);
      void wakeWorkerA ();
      WorkerNotice consumeNotice ();

      /* Worker B low-latency sector warm-up (waits up to 15ms to avoid flicker on warm data). */
      bool warmSector (int volIdx, long sect);

      /* Rescan barrier: freezes both lanes, waits for idle, runs fn(), bumps listGen if changed. */
      bool runWithListBarrier (const std::function<bool ()> &rescanFn, bool *ranOut = nullptr);

    private:
      enum class PublishResult
      {
	Ok = 0,
	Pending,
	Failed,
	FailedIo
      };

      enum class WorkerAState
      {
	Idle = 0,
	Frozen,
	CommitPending,
	Refreshing,
	SamplingResidency,
	Scanning
      };

      enum class ShadowOwner
      {
	None = 0,
	Progressive,
	Refresh
      };

      struct WorkerAContext
      {
	ShadowOwner shadowOwner = ShadowOwner::None;
	bool commitPending = false;
	unsigned shadowListGen = 0;
	bool committed = false;
	unsigned commitFrame = 0;
	struct timespec lastProg{0, 0};
      };

      struct WorkerATask
      {
	WorkerAState state = WorkerAState::Idle;
	unsigned listGen = 0;
	int residVolIdx = -1;
      };

      void wakeUi ();
      void postNotice (WorkerNotice notice);
      bool waitUiIdle (std::unique_lock<std::mutex> &pubLock, int maxSteps);
      void resetShadowWrites () noexcept;
      void commitAllShadows () noexcept;
      PublishResult refreshAndPublish ();

      WorkerATask selectWorkerATaskLocked (WorkerAContext &ctx);
      WorkerATask acquireNextWorkerATask (WorkerAContext &ctx);
      void releaseWorkerABusy () noexcept;
      void runPendingCommit (WorkerAContext &ctx, unsigned curListGen);
      void runRefreshTask (WorkerAContext &ctx, unsigned curListGen);
      void runResidencyTask (int residVi);
      bool ensureProgShadow (WorkerAContext &ctx, unsigned curListGen);
      void runScanSliceTask (WorkerAContext &ctx, unsigned curListGen, bool &throttleOut);
      void handleWorkerAOom (WorkerAContext &ctx, WorkerAState failedState);

      void workerAMain ();
      void workerBMain ();

      VolumeRepository &vols_;
      FileDiscovery &discovery_;
      const DiskIoMonitor &io_;
      std::atomic<bool> &hold_;
      std::atomic<unsigned> &refreshGen_;

      std::thread workerA_;
      std::thread workerB_;
      bool started_ = false;
      std::atomic<bool> stop_{false};
      int pipeRd_ = -1;
      int pipeWr_ = -1;

      std::mutex aMx_;
      std::condition_variable aCv_;
      bool aRefreshReq_ = false;
      WorkerNotice notice_ = WorkerNotice::None;
      bool aBusy_ = false;
      int aResidVi_ = -1;
      unsigned listGen_ = 0;

      std::atomic<unsigned> uiFrames_{0};
      std::atomic<long> lastKeySec_{0};

      std::mutex pubMx_;
      std::condition_variable pubCv_;
      int uiReading_ = 0;

      std::mutex bMx_;
      std::condition_variable bCv_;
      unsigned bReqSeq_ = 0;
      unsigned bDoneSeq_ = 0;
      bool bBusy_ = false;
      int bVol_ = -1;
      long bSect_ = -1;
      int bDoneVol_ = -1;
      long bDoneSect_ = -1;
      std::vector<char> bBuf_;

      std::atomic<bool> listFrozen_{false};
      int ioLimitMbS_ = kDefaultIoLimitMbS;
      IoThrottle scanThrottle_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_WORKER_POOL_HPP_
