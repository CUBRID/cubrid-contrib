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

#ifndef CUB_VOLMAP_ANALYSIS_FRAGMENTATION_ANALYZER_HPP_
#define CUB_VOLMAP_ANALYSIS_FRAGMENTATION_ANALYZER_HPP_

#include <vector>

#include "storage/FileRegistry.hpp"
#include "storage/Volume.hpp"

namespace cub_volmap
{
  struct FragmentationEntry
  {
    int fileIdx = -1;
    int volid = 0;
    long sectors = 0;
    long extents = 0;
    int peerIdx = -1;
    long peerBoundaries = 0;
    double density = 0.0; // extents / sectors
  };

  /* Walks a volume's sector ownership array to compute per-file extents,
   * interleaving peers, and maintenance priority ranking. */
  class FragmentationAnalyzer
  {
    public:
      static constexpr int kTopN = 5;

      static std::vector<FragmentationEntry> analyzeVolume (const Volume &vol, const FileRegistry &files);
      static long idealSequentialReads (long sectors) noexcept { return (sectors > 0) ? sectors : 0; }
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_ANALYSIS_FRAGMENTATION_ANALYZER_HPP_
