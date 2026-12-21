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

#ifndef CUB_VOLMAP_STORAGE_VOLUME_LAYOUT_HPP_
#define CUB_VOLMAP_STORAGE_VOLUME_LAYOUT_HPP_

#include "ondisk/CubridHeaders.hpp"

#include <cstddef>
#include <string>

namespace cub_volmap
{
  enum class VolumeLayout
  {
    Unknown = 0, // version not determined: do not print shifted fields
    V101,        // 10.1: no page watermark, no vol_creation
    Pre114,      // 10.2 .. 11.3: watermark present, no vol_creation
    V114Plus     // >= 11.4: vol_creation present (matches DISK_VOLUME_HEADER struct)
  };

  struct VersionSpec
  {
    int major = 0;
    int minor = 0;
    const char *label = "";
    VolumeLayout layout = VolumeLayout::Unknown;
  };

  enum class VersionRelation
  {
    Unknown = 0,
    Exact,
    BelowMin,
    AboveMax,
    BetweenKnown
  };

  struct VersionMatch
  {
    VersionRelation relation = VersionRelation::Unknown;
    bool supported = false;
    std::string detectedVersion;
    const char *appliedSpec = "";
    VolumeLayout appliedLayout = VolumeLayout::Unknown;
  };

  struct VolumeChainHeader
  {
    bool valid = false;
    INT16 volid = -1;
    INT16 nextVolId = -1;
    std::string volFullname;
    std::string nextVolFullname;
    bool shiftKnown = false;
    int shift = 0;
  };

  /* Probes and classifies CUBRID on-disk volume/page layout from the single supported-version table. */
  class VolumeLayoutDetector
  {
    public:
      static const VersionSpec &minSupported () noexcept;
      static const VersionSpec &maxSupported () noexcept;
      static std::string supportedRangeString ();
      static VersionMatch resolveVersion (const std::string &release);
      static VersionMatch makeBelowMinMatch (const std::string &detectedLabel);
      static std::string unsupportedBanner (const std::string &detected, const std::string &appliedSpec);

      static VolumeLayout probeVolume (const std::string &path);
      static int userAreaSize (VolumeLayout layout, int iopagesize) noexcept;
      static const char *layoutName (VolumeLayout layout) noexcept;
      static int probeVolCreation (const char *page0) noexcept;
      static bool parseChainHeader (const char *page0, size_t len, VolumeChainHeader &out);
      static bool readChainHeaderFromFile (const std::string &path, VolumeChainHeader &out);

    private:
      static int probeWatermark (const std::string &path, int fd, int iopagesize);
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_VOLUME_LAYOUT_HPP_
