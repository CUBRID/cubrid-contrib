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

#ifndef CUB_VOLMAP_ONDISK_CUBRID_HEADERS_HPP_
#define CUB_VOLMAP_ONDISK_CUBRID_HEADERS_HPP_

#include "config.h"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "oid.h"
#include "object_representation_constants.h"
#if !defined (OR_MVCC_FLAG_SHIFT_BITS) && defined (OR_RECORD_FLAG_SHIFT_BITS)
#define OR_MVCC_FLAG_SHIFT_BITS OR_RECORD_FLAG_SHIFT_BITS
#endif
#if !defined (OR_MVCC_FLAG_MASK)
#if defined (OR_RECORD_MVCC_FLAG_MASK)
#define OR_MVCC_FLAG_MASK OR_RECORD_MVCC_FLAG_MASK
#elif defined (OR_RECORD_FLAG_MASK)
#define OR_MVCC_FLAG_MASK OR_RECORD_FLAG_MASK
#endif
#endif
#if !defined (OR_RECORD_FLAG_HAS_OOS)
#define OR_RECORD_FLAG_HAS_OOS 0x08
#endif
#if !defined (OR_VAR_FLAG_MASK)
#define OR_VAR_FLAG_MASK 0x3
#endif
#include "file_io.h"
#include "storage_ondisk_layout.hpp"

namespace cub_volmap
{
  /* Highest volid the engine issues: LOG_MAX_DBVOLID = VOLID_MAX - 1 = SHRT_MAX - 1. */
  constexpr int kMaxVolId = 32766;
  /* Vinf entry naming the active log: LOG_DBLOG_ACTIVE_VOLID */
  constexpr int kActiveLogVolId = -2;
  /* Pages sampled to decide whether the page watermark is present */
  constexpr int kWatermarkSamples = 32;
  constexpr int kWatermarkMinSamples = 4;
  constexpr int kMaxFiles = 65536;
  constexpr int kSectNPages = DISK_SECTOR_NPAGES;
  constexpr int kAutoSweepMax = 256;
  constexpr int kTdeSampleSectors = 64;
  constexpr int kIoBusyPct = 80;
  constexpr int kDefaultIoLimitMbS = 0;
  constexpr double kServerIoBusyMbS = 10.0;
  constexpr int kJsonSchemaVersion = 1;
  static_assert (PAGE_VACUUM_DATA == 13, "PAGE_VACUUM_DATA enum value changed");
  static_assert (PAGE_OOS == 14, "PAGE_OOS enum value changed");

  /* Legacy PAGE_OVERFLOW chunk headers (OVERFLOW_FIRST_PART = next_vpid + length,
   * OVERFLOW_REST_PART = next_vpid). */
  constexpr int kOvfFirstHdrBytes = 12;
  constexpr int kOvfRestHdrBytes = 8;
  static_assert (sizeof (VPID) == 8, "VPID size mismatch");

  inline bool isPageOos (int ptype) noexcept
  {
    return ptype == PAGE_OOS;
  }

  inline bool isSlottedDataPage (int ptype) noexcept
  {
    return ptype == PAGE_HEAP || ptype == PAGE_BTREE || ptype == PAGE_CATALOG || isPageOos (ptype);
  }

  inline int userAreaOffset () noexcept
  {
    return static_cast<int> (offsetof (FILEIO_PAGE, page));
  }

  static_assert (sizeof (DB_VOLPURPOSE) == sizeof (INT32), "DB_VOLPURPOSE size mismatch");
  static_assert (sizeof (DB_VOLTYPE) == sizeof (INT32), "DB_VOLTYPE size mismatch");
  static_assert (sizeof (FILE_TYPE) == sizeof (INT32), "FILE_TYPE size mismatch");

  inline INT32 readRawVolPurpose (const char *vhdrBase) noexcept
  {
    INT32 raw = 0;
    std::memcpy (&raw, vhdrBase + offsetof (DISK_VOLUME_HEADER, purpose), sizeof (raw));
    return raw;
  }

  inline INT32 readRawVolType (const char *vhdrBase) noexcept
  {
    INT32 raw = 0;
    std::memcpy (&raw, vhdrBase + offsetof (DISK_VOLUME_HEADER, type), sizeof (raw));
    return raw;
  }

  inline INT32 readRawFileType (const FILE_HEADER &fhead) noexcept
  {
    INT32 raw = 0;
    std::memcpy (&raw, reinterpret_cast<const char *> (&fhead) + offsetof (FILE_HEADER, type), sizeof (raw));
    return raw;
  }
} // namespace cub_volmap

#endif // CUB_VOLMAP_ONDISK_CUBRID_HEADERS_HPP_
