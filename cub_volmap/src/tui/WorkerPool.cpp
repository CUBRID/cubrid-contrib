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

#include "tui/WorkerPool.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

namespace cub_volmap
{
  WorkerPool::WorkerPool (VolumeRepository &vols, FileDiscovery &discovery, const DiskIoMonitor &io,
			  std::atomic<bool> &holdFlag, std::atomic<unsigned> &refreshGen, int ioLimitMbS)
    : vols_ (vols), discovery_ (discovery), io_ (io), hold_ (holdFlag), refreshGen_ (refreshGen),
      ioLimitMbS_ (ioLimitMbS > 0 ? ioLimitMbS : 0), scanThrottle_ (ioLimitMbS > 0 ? ioLimitMbS : 0)
  {
  }

  WorkerPool::~WorkerPool ()
  {
    stop ();
  }

  void WorkerPool::wakeUi ()
  {
    if (pipeWr_ >= 0)
      {
	char c = 1;
	(void) !write (pipeWr_, &c, 1);
      }
  }

  void WorkerPool::drainWakeups ()
  {
    if (pipeRd_ < 0)
      {
	return;
      }
    char dr[64];
    while (read (pipeRd_, dr, sizeof (dr)) > 0)
      {
      }
  }

  void WorkerPool::beginUiRead ()
  {
    std::lock_guard<std::mutex> lk (pubMx_);
    uiReading_ = 1;
  }

  void WorkerPool::endUiRead ()
  {
    std::lock_guard<std::mutex> lk (pubMx_);
    uiReading_ = 0;
    pubCv_.notify_all ();
  }

  void WorkerPool::noteKeypress () noexcept
  {
    struct timespec ts;
    clock_gettime (CLOCK_MONOTONIC, &ts);
    lastKeySec_.store (ts.tv_sec, std::memory_order_relaxed);
  }

  void WorkerPool::requestRefresh (int residencyVolIdx)
  {
    {
      std::lock_guard<std::mutex> lk (aMx_);
      aRefreshReq_ = true;
      if (notice_ == WorkerNotice::RefreshFailed || notice_ == WorkerNotice::RefreshIoFailed)
	{
	  notice_ = WorkerNotice::None;
	}
      if (residencyVolIdx >= 0)
	{
	  aResidVi_ = residencyVolIdx;
	}
    }
    aCv_.notify_all ();
  }

  void WorkerPool::requestResidency (int volIdx)
  {
    if (volIdx < 0)
      {
	return;
      }
    {
      std::lock_guard<std::mutex> lk (aMx_);
      aResidVi_ = volIdx;
    }
    aCv_.notify_all ();
  }

  void WorkerPool::wakeWorkerA ()
  {
    std::lock_guard<std::mutex> lk (aMx_);
    aCv_.notify_all ();
  }

  WorkerNotice WorkerPool::consumeNotice ()
  {
    std::lock_guard<std::mutex> lk (aMx_);
    const WorkerNotice n = notice_;
    notice_ = WorkerNotice::None;
    return n;
  }

  void WorkerPool::postNotice (WorkerNotice notice)
  {
    {
      std::lock_guard<std::mutex> lk (aMx_);
      notice_ = notice;
    }
    wakeUi ();
  }

  bool WorkerPool::waitUiIdle (std::unique_lock<std::mutex> &pubLock, int maxSteps)
  {
    for (int guard = 0; uiReading_ != 0 && guard < maxSteps && !stop_.load (std::memory_order_relaxed); guard++)
      {
	pubCv_.wait_for (pubLock, std::chrono::milliseconds (2));
      }
    return (uiReading_ == 0 && !stop_.load (std::memory_order_relaxed));
  }

  void WorkerPool::resetShadowWrites () noexcept
  {
    discovery_.files ().useReadAsWrite ();
    discovery_.invalidateTrackerCache ();
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	vols_.at (vi).useReadAsWrite ();
      }
  }

  void WorkerPool::commitAllShadows () noexcept
  {
    discovery_.files ().commitShadow ();
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	vols_.at (vi).commitShadowBuffers ();
      }
  }

  WorkerPool::PublishResult WorkerPool::refreshAndPublish ()
  {
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	bool created = false;
	if (!vols_.at (vi).prepareShadowBuffers (created))
	  {
	    resetShadowWrites ();
	    return PublishResult::Failed;
	  }
      }
    bool ioErr = false;
    if (!discovery_.files ().prepareShadow () || !discovery_.refresh (&ioErr, &stop_))
      {
	resetShadowWrites ();
	return ioErr ? PublishResult::FailedIo : PublishResult::Failed;
      }

    std::unique_lock<std::mutex> pubLock (pubMx_);
    if (!waitUiIdle (pubLock, 50))
      {
	if (stop_.load (std::memory_order_relaxed))
	  {
	    resetShadowWrites ();
	    return PublishResult::Failed;
	  }
	return PublishResult::Pending;
      }
    commitAllShadows ();
    refreshGen_.fetch_add (1, std::memory_order_release);
    return PublishResult::Ok;
  }

  WorkerPool::WorkerATask WorkerPool::selectWorkerATaskLocked (WorkerAContext &ctx)
  {
    if (ctx.commitPending && ctx.shadowListGen != listGen_)
      {
	const bool wasProg = (ctx.shadowOwner == ShadowOwner::Progressive);
	resetShadowWrites ();
	ctx.commitPending = false;
	ctx.shadowOwner = ShadowOwner::None;
	if (wasProg && discovery_.isScanActive ())
	  {
	    discovery_.beginProgressive ();
	    if (discovery_.files ().count () == 0)
	      {
		discovery_.resetTrackerState ();
	      }
	  }
      }
    if (ctx.commitPending && (ctx.shadowOwner == ShadowOwner::Progressive || !aRefreshReq_))
      {
	return WorkerATask{WorkerAState::CommitPending, listGen_, -1};
      }
    if (aRefreshReq_)
      {
	if (ctx.commitPending && ctx.shadowOwner == ShadowOwner::Refresh)
	  {
	    resetShadowWrites ();
	  }
	aRefreshReq_ = false;
	ctx.commitPending = false;
	ctx.shadowOwner = ShadowOwner::None;
	return WorkerATask{WorkerAState::Refreshing, listGen_, -1};
      }
    if (aResidVi_ >= 0)
      {
	const int vi = aResidVi_;
	aResidVi_ = -1;
	return WorkerATask{WorkerAState::SamplingResidency, listGen_, vi};
      }
    if (discovery_.isScanActive () && !hold_.load (std::memory_order_relaxed))
      {
	return WorkerATask{WorkerAState::Scanning, listGen_, -1};
      }
    return WorkerATask{};
  }

  WorkerPool::WorkerATask WorkerPool::acquireNextWorkerATask (WorkerAContext &ctx)
  {
    std::unique_lock<std::mutex> lk (aMx_);
    while (!stop_.load (std::memory_order_acquire))
      {
	if (listFrozen_.load (std::memory_order_acquire))
	  {
	    aCv_.wait_for (lk, std::chrono::milliseconds (200));
	    continue;
	  }
	const WorkerATask task = selectWorkerATaskLocked (ctx);
	if (task.state != WorkerAState::Idle)
	  {
	    aBusy_ = true;
	    return task;
	  }
	aCv_.wait (lk);
      }
    return WorkerATask{};
  }

  void WorkerPool::releaseWorkerABusy () noexcept
  {
    std::lock_guard<std::mutex> lk (aMx_);
    if (aBusy_)
      {
	aBusy_ = false;
	aCv_.notify_all ();
      }
  }

  void WorkerPool::runPendingCommit (WorkerAContext &ctx, unsigned curListGen)
  {
    {
      std::lock_guard<std::mutex> lk (aMx_);
      if (ctx.shadowListGen != curListGen || ctx.shadowListGen != listGen_)
	{
	  return;
	}
    }
    std::unique_lock<std::mutex> pubLock (pubMx_);
    if (!waitUiIdle (pubLock, 50))
      {
	return;
      }
    const bool wasRefresh = (ctx.shadowOwner == ShadowOwner::Refresh);
    const bool wasProg = (ctx.shadowOwner == ShadowOwner::Progressive);
    commitAllShadows ();
    if (wasProg)
      {
	discovery_.finishScan ();
      }
    refreshGen_.fetch_add (1, std::memory_order_release);
    ctx.commitPending = false;
    ctx.shadowOwner = ShadowOwner::None;
    pubLock.unlock ();

    if (wasRefresh)
      {
	ctx.committed = true;
	ctx.commitFrame = uiFrames_.load (std::memory_order_relaxed);
	postNotice (WorkerNotice::RefreshDone);
      }
    else
      {
	wakeUi ();
      }
  }

  void WorkerPool::runRefreshTask (WorkerAContext &ctx, unsigned curListGen)
  {
    for (int guard = 0; ctx.committed && uiFrames_.load (std::memory_order_relaxed) == ctx.commitFrame && guard < 30
			&& !stop_.load (std::memory_order_relaxed);
	 guard++)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (10));
      }
    switch (refreshAndPublish ())
      {
      case PublishResult::Ok:
	ctx.shadowOwner = ShadowOwner::None;
	ctx.commitPending = false;
	ctx.committed = true;
	ctx.commitFrame = uiFrames_.load (std::memory_order_relaxed);
	postNotice (WorkerNotice::RefreshDone);
	break;
      case PublishResult::Pending:
	ctx.shadowOwner = ShadowOwner::Refresh;
	ctx.commitPending = true;
	ctx.shadowListGen = curListGen;
	break;
      case PublishResult::Failed:
	ctx.shadowOwner = ShadowOwner::None;
	ctx.commitPending = false;
	postNotice (WorkerNotice::RefreshFailed);
	break;
      case PublishResult::FailedIo:
	ctx.shadowOwner = ShadowOwner::None;
	ctx.commitPending = false;
	postNotice (WorkerNotice::RefreshIoFailed);
	break;
      }
  }

  void WorkerPool::runResidencyTask (int residVi)
  {
    if (residVi < 0 || residVi >= vols_.count ())
      {
	return;
      }
    ResidencyData next;
    const bool ok = vols_.at (residVi).sampleResidency (next);
    if (!ok && !next.untrusted)
      {
	return;
      }
    std::unique_lock<std::mutex> pubLock (pubMx_);
    if (waitUiIdle (pubLock, 100))
      {
	vols_.at (residVi).commitResidency (std::move (next));
	wakeUi ();
      }
    else if (!stop_.load (std::memory_order_relaxed))
      {
	pubLock.unlock ();
	std::lock_guard<std::mutex> lk (aMx_);
	if (aResidVi_ < 0)
	  {
	    aResidVi_ = residVi;
	  }
      }
  }

  bool WorkerPool::ensureProgShadow (WorkerAContext &ctx, unsigned curListGen)
  {
    if (ctx.shadowOwner == ShadowOwner::Progressive && ctx.shadowListGen == curListGen)
      {
	return true;
      }
    bool ok = true;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	if (!vols_.at (vi).prepareProgressiveShadow ())
	  {
	    ok = false;
	    break;
	  }
      }
    if (ok && !discovery_.files ().isShadowActive ())
      {
	ok = discovery_.files ().prepareShadow ();
      }
    if (!ok)
      {
	resetShadowWrites ();
	ctx.shadowOwner = ShadowOwner::None;
	ctx.commitPending = false;
	discovery_.abortScan ();
	postNotice (WorkerNotice::ScanFailed);
	return false;
      }
    ctx.shadowOwner = ShadowOwner::Progressive;
    ctx.shadowListGen = curListGen;
    return true;
  }

  void WorkerPool::runScanSliceTask (WorkerAContext &ctx, unsigned curListGen, bool &throttleOut)
  {
    throttleOut = false;
    if (!ensureProgShadow (ctx, curListGen))
      {
	return;
      }
    struct timespec now;
    clock_gettime (CLOCK_MONOTONIC, &now);
    const bool idle = (now.tv_sec - lastKeySec_.load (std::memory_order_relaxed)) > 2;
    const bool busy = io_.isBusy ();
    const int effRate = (ioLimitMbS_ > 0) ? (busy ? std::max (5, ioLimitMbS_ / 4) : ioLimitMbS_) : 0;
    scanThrottle_.setRateMbS (effRate);
    const bool done = discovery_.stepProgressive (busy ? 128 : 1024, idle && !busy, true, busy,
						  (effRate > 0) ? &scanThrottle_ : nullptr);
    throttleOut = (busy && !done);

    clock_gettime (CLOCK_MONOTONIC, &now);
    const long sinceMs
	= (now.tv_sec - ctx.lastProg.tv_sec) * 1000 + (now.tv_nsec - ctx.lastProg.tv_nsec) / 1000000;
    if (!done && sinceMs < 150)
      {
	return;
      }
    std::unique_lock<std::mutex> pubLock (pubMx_);
    if (waitUiIdle (pubLock, 50))
      {
	if (done)
	  {
	    commitAllShadows ();
	    discovery_.finishScan ();
	    ctx.shadowOwner = ShadowOwner::None;
	    refreshGen_.fetch_add (1, std::memory_order_release);
	  }
	else
	  {
	    discovery_.files ().copyShadowToRead ();
	    for (int vi = 0; vi < vols_.count (); vi++)
	      {
		vols_.at (vi).copyShadowToRead ();
	      }
	    discovery_.publishScanSlice ();
	  }
	ctx.lastProg = now;
	wakeUi ();
      }
    else if (done && !stop_.load (std::memory_order_relaxed))
      {
	ctx.commitPending = true;
      }
  }

  void WorkerPool::handleWorkerAOom (WorkerAContext &ctx, WorkerAState failedState)
  {
    resetShadowWrites ();
    ctx.shadowOwner = ShadowOwner::None;
    ctx.commitPending = false;
    if (failedState == WorkerAState::Scanning || discovery_.isScanActive ())
      {
	discovery_.abortScan ();
      }
    postNotice ((failedState == WorkerAState::Scanning) ? WorkerNotice::ScanFailed : WorkerNotice::RefreshFailed);
  }

  void WorkerPool::workerAMain ()
  {
    struct BusyGuard
    {
      WorkerPool &pool;
      bool armed = true;
      void release () noexcept
      {
	if (armed)
	  {
	    armed = false;
	    pool.releaseWorkerABusy ();
	  }
      }
      ~BusyGuard () { release (); }
    };

    WorkerAContext ctx;
    while (!stop_.load (std::memory_order_acquire))
      {
	const WorkerATask task = acquireNextWorkerATask (ctx);
	if (task.state == WorkerAState::Idle || task.state == WorkerAState::Frozen)
	  {
	    continue;
	  }

	BusyGuard busyGuard{*this};
	bool throttle = false;
	try
	  {
	    switch (task.state)
	      {
	      case WorkerAState::CommitPending:
		runPendingCommit (ctx, task.listGen);
		break;
	      case WorkerAState::Refreshing:
		runRefreshTask (ctx, task.listGen);
		break;
	      case WorkerAState::SamplingResidency:
		runResidencyTask (task.residVolIdx);
		break;
	      case WorkerAState::Scanning:
		runScanSliceTask (ctx, task.listGen, throttle);
		break;
	      case WorkerAState::Idle:
	      case WorkerAState::Frozen:
		break;
	      }
	  }
	catch (const std::bad_alloc &)
	  {
	    handleWorkerAOom (ctx, task.state);
	  }
	busyGuard.release ();
	if (throttle)
	  {
	    std::this_thread::sleep_for (std::chrono::milliseconds (200));
	  }
      }
  }

  void WorkerPool::workerBMain ()
  {
    std::unique_lock<std::mutex> lk (bMx_);
    while (!stop_.load (std::memory_order_acquire))
      {
	if (bReqSeq_ == bDoneSeq_)
	  {
	    bCv_.wait (lk);
	    continue;
	  }
	if (listFrozen_.load (std::memory_order_acquire))
	  {
	    bCv_.wait_for (lk, std::chrono::milliseconds (5));
	    continue;
	  }
	const unsigned seq = bReqSeq_;
	const int v = bVol_;
	const long sect = bSect_;
	bBusy_ = true;
	lk.unlock ();

	bool okRead = true;
	try
	  {
	    if (v >= 0 && v < vols_.count () && sect >= 0)
	      {
		Volume &vol = vols_.at (v);
		const size_t need = static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
		if (bBuf_.size () < need)
		  {
		    bBuf_.resize (need);
		  }
		(void) vol.readRaw (bBuf_.data (), need, static_cast<off_t> (sect) * static_cast<off_t> (need));
	      }
	  }
	catch (const std::bad_alloc &)
	  {
	    okRead = false;
	  }

	lk.lock ();
	bBusy_ = false;
	bDoneSeq_ = seq;
	bDoneVol_ = v;
	bDoneSect_ = sect;
	(void) okRead;
	bCv_.notify_all ();
	if (bReqSeq_ == seq)
	  {
	    wakeUi ();
	  }
      }
  }

  bool WorkerPool::warmSector (int vi, long sect)
  {
    if (!started_)
      {
	return true;
      }
    std::unique_lock<std::mutex> lk (bMx_);
    if (bDoneSeq_ == bReqSeq_ && bDoneVol_ == vi && bDoneSect_ == sect)
      {
	return true;
      }
    if (!(bReqSeq_ != bDoneSeq_ && bVol_ == vi && bSect_ == sect))
      {
	bVol_ = vi;
	bSect_ = sect;
	bReqSeq_++;
	bCv_.notify_all ();
      }
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::milliseconds (15);
    while (bDoneSeq_ != bReqSeq_)
      {
	if (bCv_.wait_until (lk, deadline) == std::cv_status::timeout)
	  {
	    break;
	  }
      }
    return (bDoneSeq_ == bReqSeq_ && bDoneVol_ == vi && bDoneSect_ == sect);
  }

  bool WorkerPool::runWithListBarrier (const std::function<bool ()> &rescanFn, bool *ranOut)
  {
    if (!started_)
      {
	if (ranOut != nullptr)
	  {
	    *ranOut = true;
	  }
	return rescanFn ();
      }
    listFrozen_.store (true, std::memory_order_release);

    bool aIdle = false;
    {
      std::unique_lock<std::mutex> lk (aMx_);
      for (int guard = 0; aBusy_ && guard < 20; guard++)
	{
	  aCv_.wait_for (lk, std::chrono::milliseconds (5));
	}
      aIdle = !aBusy_;
    }

    bool listChanged = false;
    bool ran = false;
    {
      std::unique_lock<std::mutex> lk (bMx_);
      for (int guard = 0; bBusy_ && guard < 20; guard++)
	{
	  bCv_.wait_for (lk, std::chrono::milliseconds (5));
	}
      const bool bIdle = !bBusy_;
      if (aIdle && bIdle)
	{
	  ran = true;
	  listChanged = rescanFn ();
	}
    }
    if (ranOut != nullptr)
      {
	*ranOut = ran;
      }

    if (listChanged)
      {
	{
	  std::lock_guard<std::mutex> lk (aMx_);
	  listGen_++;
	  aResidVi_ = -1;
	}
	{
	  std::lock_guard<std::mutex> lk (bMx_);
	  bVol_ = -1;
	  bDoneVol_ = -1;
	  bDoneSect_ = -1;
	  bReqSeq_ = bDoneSeq_;
	}
      }

    listFrozen_.store (false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk (aMx_);
      aCv_.notify_all ();
    }
    {
      std::lock_guard<std::mutex> lk (bMx_);
      bCv_.notify_all ();
    }
    return listChanged;
  }

  bool WorkerPool::start ()
  {
    int pfd[2];
    if (pipe (pfd) != 0)
      {
	return false;
      }
    vols_.pinAllFds ();
    discovery_.setStopFlag (&stop_);
    (void) fcntl (pfd[0], F_SETFL, fcntl (pfd[0], F_GETFL, 0) | O_NONBLOCK);
    (void) fcntl (pfd[1], F_SETFL, fcntl (pfd[1], F_GETFL, 0) | O_NONBLOCK);
    pipeRd_ = pfd[0];
    pipeWr_ = pfd[1];
    stop_.store (false, std::memory_order_relaxed);

    try
      {
	workerA_ = std::thread (&WorkerPool::workerAMain, this);
	workerB_ = std::thread (&WorkerPool::workerBMain, this);
      }
    catch (...)
      {
	stop ();
	resetShadowWrites ();
	return false;
      }
    started_ = true;
    return true;
  }

  void WorkerPool::stop ()
  {
    if (!started_ && pipeRd_ < 0 && pipeWr_ < 0)
      {
	discovery_.setStopFlag (nullptr);
	stop_.store (false, std::memory_order_release);
	return;
      }
    stop_.store (true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk (aMx_);
      aCv_.notify_all ();
    }
    {
      std::lock_guard<std::mutex> lk (bMx_);
      bCv_.notify_all ();
    }
    {
      std::lock_guard<std::mutex> lk (pubMx_);
      pubCv_.notify_all ();
    }
    if (workerA_.joinable ())
      {
	workerA_.join ();
      }
    if (workerB_.joinable ())
      {
	workerB_.join ();
      }
    if (pipeRd_ >= 0)
      {
	close (pipeRd_);
	pipeRd_ = -1;
      }
    if (pipeWr_ >= 0)
      {
	close (pipeWr_);
	pipeWr_ = -1;
      }
    bBuf_.clear ();
    started_ = false;
    discovery_.setStopFlag (nullptr);
    stop_.store (false, std::memory_order_release);
  }
} // namespace cub_volmap
