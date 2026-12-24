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

#ifndef CUB_VOLMAP_CORE_OPTIONS_HPP_
#define CUB_VOLMAP_CORE_OPTIONS_HPP_

#include <bitset>
#include <cstdint>
#include <string>
#include <vector>

#include "ondisk/CubridHeaders.hpp"

namespace cub_volmap
{
  /* Volume ID selection filter covering the full engine range [0..kMaxVolId]. */
  class VolIdFilter
  {
    public:
      void enable () noexcept { enabled_ = true; }
      bool isEnabled () const noexcept { return enabled_; }

      void select (int volid);
      bool isSelected (int volid) const noexcept;
      const std::vector<int> &requestedIds () const noexcept { return requested_; }

    private:
      bool enabled_ = false;
      std::bitset<kMaxVolId + 1> bits_;
      std::vector<int> requested_;
  };

  /* Parsed CLI configuration value object. */
  struct Options
  {
    std::string dbArg;
    std::string dbName;
    std::string outputFile;
    std::string bufmapPath;
    std::string tempPath;

    int width = 0;         // 0 = auto (terminal width)
    int rows = 20;
    int tickSec = 2;
    int warnIdlePct = 0;   // 0 = disabled
    int ioLimitMbS = kDefaultIoLimitMbS; // 0 = unlimited

    bool wide = false;
    bool plain = false;
    bool deep = false;
    bool fullSweep = false;
    bool noTracker = false;
    bool full = false;
    bool interactive = false;
    bool residency = false;
    bool bufmap = false;
    bool check = false;
    bool json = false;
    bool help = false;

    VolIdFilter volFilter;

    /* Normalize derived fields (dbName, width, rows, tickSec, outputFile->plain). */
    void finalize ();
  };

  enum class ParseStatus
  {
    Ok,
    Help,
    Version,
    Error
  };

  class OptionParser
  {
    public:
      static ParseStatus parse (int argc, char **argv, Options &out);
      static void printUsage (const char *argv0);
      static void printVersion ();
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_CORE_OPTIONS_HPP_
