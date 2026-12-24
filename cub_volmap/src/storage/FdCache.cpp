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

#include "storage/FdCache.hpp"
#include "storage/Volume.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    int openVerified (const Volume &vol) noexcept
    {
      const int fd = open (vol.path ().c_str (), O_RDONLY | O_CLOEXEC);
      if (fd < 0)
	{
	  return -1;
	}
      if (vol.inodeNum () != 0)
	{
	  struct stat st{};
	  if (fstat (fd, &st) != 0 || !vol.sameInode (st))
	    {
	      const int err = (errno != 0) ? errno : ESTALE;
	      close (fd);
	      errno = (vol.inodeNum () != 0) ? ESTALE : err;
	      return -1;
	    }
	}
      return fd;
    }

    ssize_t preadRetry (int fd, void *buf, size_t len, off_t off) noexcept
    {
      ssize_t n = 0;
      do
	{
	  n = ::pread (fd, buf, len, off);
	}
      while (n < 0 && errno == EINTR);
      return n;
    }
  } // namespace

  void FdCache::setPinned (bool pinned) noexcept
  {
    std::lock_guard<std::mutex> lk (pinMx_);
    pinned_ = pinned;
    if (pinned)
      {
	for (int i = 0; i < kMaxOpenFds; i++)
	  {
	    if (slots_[i] != nullptr)
	      {
		if (slots_[i]->rawFd () >= 0)
		  {
		    if (slots_[i]->isTempPurpose ())
		      {
			close (slots_[i]->rawFd ());
			slots_[i]->setRawFd (-1);
		      }
		    else
		      {
			pinnedCount_++;
		      }
		  }
		slots_[i] = nullptr;
	      }
	  }
	struct rlimit rl{};
	if (getrlimit (RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0)
	  {
	    const rlim_t avail = (rl.rlim_cur > 72) ? (rl.rlim_cur - 64) : 8;
	    maxPinned_ = static_cast<int> (std::min<rlim_t> (avail, 65536));
	  }
	else
	  {
	    maxPinned_ = 4096;
	  }
      }
  }

  int FdCache::acquire (Volume &vol)
  {
    if (pinned_)
      {
	/* Never pin temporary volumes so deleted/recreated spill files release disk space immediately. */
	if (vol.isTempPurpose ())
	  {
	    return -1;
	  }
	int fd = vol.rawFd ();
	if (fd >= 0)
	  {
	    return fd;
	  }
	std::lock_guard<std::mutex> lk (pinMx_);
	fd = vol.rawFd ();
	if (fd < 0)
	  {
	    if (pinnedCount_ >= maxPinned_)
	      {
		if (!vol.fdPinOverflowRecorded ())
		  {
		    vol.setFdPinOverflowRecorded (true);
		    pinOverflowCount_.fetch_add (1, std::memory_order_relaxed);
		  }
		errno = EMFILE;
		return -1;
	      }
	    fd = openVerified (vol);
	    if (fd >= 0)
	      {
		vol.setRawFd (fd);
		pinnedCount_++;
	      }
	    else if (errno == EMFILE || errno == ENFILE)
	      {
		if (!vol.fdPinOverflowRecorded ())
		  {
		    vol.setFdPinOverflowRecorded (true);
		    pinOverflowCount_.fetch_add (1, std::memory_order_relaxed);
		  }
	      }
	  }
	return fd;
      }

    if (vol.rawFd () >= 0)
      {
	int i = 0;
	for (; i < kMaxOpenFds && slots_[i] != &vol; i++)
	  {
	  }
	if (i < kMaxOpenFds)
	  {
	    for (; i > 0; i--)
	      {
		slots_[i] = slots_[i - 1];
	      }
	    slots_[0] = &vol;
	    return vol.rawFd ();
	  }
      }

    if (slots_[kMaxOpenFds - 1] != nullptr)
      {
	if (slots_[kMaxOpenFds - 1]->rawFd () >= 0)
	  {
	    close (slots_[kMaxOpenFds - 1]->rawFd ());
	    slots_[kMaxOpenFds - 1]->setRawFd (-1);
	  }
      }
    for (int i = kMaxOpenFds - 1; i > 0; i--)
      {
	slots_[i] = slots_[i - 1];
      }

    int fd = vol.rawFd ();
    if (fd < 0)
      {
	fd = openVerified (vol);
	vol.setRawFd (fd);
      }
    slots_[0] = (fd >= 0) ? &vol : nullptr;
    return fd;
  }

  ssize_t FdCache::preadVolume (Volume &vol, void *buf, size_t len, off_t off)
  {
    if (pinned_)
      {
	const int fd = acquire (vol);
	if (fd >= 0)
	  {
	    return preadRetry (fd, buf, len, off);
	  }
	/* Overflow volume (when volumes > RLIMIT_NOFILE - 64): short-lived open/pread/close
	 * so FD count stays bounded without racing with other worker threads. */
	const int tmpFd = openVerified (vol);
	if (tmpFd < 0)
	  {
	    return -1;
	  }
	const ssize_t n = preadRetry (tmpFd, buf, len, off);
	const int saved = errno;
	close (tmpFd);
	errno = saved;
	return n;
      }

    const int fd = acquire (vol);
    return (fd >= 0) ? preadRetry (fd, buf, len, off) : -1;
  }

  void FdCache::release (Volume &vol) noexcept
  {
    std::lock_guard<std::mutex> lk (pinMx_);
    for (int i = 0; i < kMaxOpenFds; i++)
      {
	if (slots_[i] == &vol)
	  {
	    slots_[i] = nullptr;
	  }
      }
    if (vol.fdPinOverflowRecorded ())
      {
	vol.setFdPinOverflowRecorded (false);
	if (pinOverflowCount_.load (std::memory_order_relaxed) > 0)
	  {
	    pinOverflowCount_.fetch_sub (1, std::memory_order_relaxed);
	  }
      }
    const int fd = vol.rawFd ();
    if (fd >= 0)
      {
	close (fd);
	vol.setRawFd (-1);
	if (pinned_ && pinnedCount_ > 0)
	  {
	    pinnedCount_--;
	  }
      }
  }
} // namespace cub_volmap
