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

#ifndef CUB_VOLMAP_STORAGE_DEEP_SCANNER_HPP_
#define CUB_VOLMAP_STORAGE_DEEP_SCANNER_HPP_

#include <cstddef>

#include "core/Options.hpp"
#include "storage/VolumeRepository.hpp"

namespace cub_volmap
{
  /* L4 deep scan: sequential sector reads inspecting SPAGE_HEADER & slots,
   * preserving pre-warm OS page cache via mincore + coalesced FADV_DONTNEED. */
  class DeepScanner
  {
    public:
      static bool verifyMincoreTrust (VolumeRepository &vols, const VolIdFilter &filter);
      static void scan (VolumeRepository &vols, const VolIdFilter &filter);

    private:
      static void returnColdCache (Volume &vol, const unsigned char *prevec, size_t o0, size_t o1, bool count);
      static size_t readAheadOsPages (const char *volPath);
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_DEEP_SCANNER_HPP_
