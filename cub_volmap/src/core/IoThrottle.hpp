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

#ifndef CUB_VOLMAP_CORE_IO_THROTTLE_HPP_
#define CUB_VOLMAP_CORE_IO_THROTTLE_HPP_

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace cub_volmap
{
  /* Token-bucket byte rate limiter for self-throttling volume reads.
   * rateMbS == 0 disables throttling. Sleeps in <= 20ms slices so stop flags respond promptly. */
  class IoThrottle
  {
    public:
      explicit IoThrottle (int mbPerSec = 0) noexcept { setRateMbS (mbPerSec); }

      void setRateMbS (int mbPerSec) noexcept
      {
	if (mbPerSec <= 0)
	  {
	    bytesPerSec_ = 0.0;
	    burstBytes_ = 0.0;
	    tokens_ = 0.0;
	    return;
	  }
	const double bps = static_cast<double> (mbPerSec) * 1024.0 * 1024.0;
	bytesPerSec_ = bps;
	burstBytes_ = bps * 0.25;
	if (burstBytes_ < 1024.0 * 1024.0)
	  {
	    burstBytes_ = 1024.0 * 1024.0;
	  }
	if (!started_ || tokens_ > burstBytes_)
	  {
	    tokens_ = burstBytes_;
	  }
      }

      double rateBytesPerSec () const noexcept { return bytesPerSec_; }

      /* Accounts for `bytes` to read/read and sleeps if over budget.
       * Returns false if interrupted by `stopFlag`. */
      bool consume (size_t bytes, const std::atomic<bool> *stopFlag = nullptr) noexcept
      {
	if (bytesPerSec_ <= 0.0 || bytes == 0)
	  {
	    return !(stopFlag != nullptr && stopFlag->load (std::memory_order_relaxed));
	  }
	const int64_t nowNs = monotonicNs ();
	if (!started_)
	  {
	    started_ = true;
	    lastNs_ = nowNs;
	    tokens_ = burstBytes_;
	  }
	else if (nowNs > lastNs_)
	  {
	    const double dtSec = static_cast<double> (nowNs - lastNs_) / 1e9;
	    tokens_ += dtSec * bytesPerSec_;
	    if (tokens_ > burstBytes_)
	      {
		tokens_ = burstBytes_;
	      }
	    lastNs_ = nowNs;
	  }

	tokens_ -= static_cast<double> (bytes);
	while (tokens_ < 0.0)
	  {
	    if (stopFlag != nullptr && stopFlag->load (std::memory_order_relaxed))
	      {
		return false;
	      }
	    const double needSec = (-tokens_) / bytesPerSec_;
	    const double sleepSec = (needSec < 0.02) ? needSec : 0.02;
	    if (sleepSec <= 0.0001)
	      {
		break;
	      }
	    struct timespec req{};
	    req.tv_sec = static_cast<time_t> (sleepSec);
	    req.tv_nsec = static_cast<long> ((sleepSec - static_cast<double> (req.tv_sec)) * 1e9);
	    struct timespec rem{};
	    (void) nanosleep (&req, &rem);

	    const int64_t afterNs = monotonicNs ();
	    if (afterNs > lastNs_)
	      {
		const double dtSec = static_cast<double> (afterNs - lastNs_) / 1e9;
		tokens_ += dtSec * bytesPerSec_;
		if (tokens_ > burstBytes_)
		  {
		    tokens_ = burstBytes_;
		  }
		lastNs_ = afterNs;
	      }
	  }
	return !(stopFlag != nullptr && stopFlag->load (std::memory_order_relaxed));
      }

    private:
      static int64_t monotonicNs () noexcept
      {
	struct timespec ts{};
	clock_gettime (CLOCK_MONOTONIC, &ts);
	return static_cast<int64_t> (ts.tv_sec) * 1000000000LL + static_cast<int64_t> (ts.tv_nsec);
      }

      double bytesPerSec_ = 0.0;
      double burstBytes_ = 0.0;
      double tokens_ = 0.0;
      int64_t lastNs_ = 0;
      bool started_ = false;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_CORE_IO_THROTTLE_HPP_
