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

#include "analysis/FragmentationAnalyzer.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace cub_volmap
{
  std::vector<FragmentationEntry> FragmentationAnalyzer::analyzeVolume (const Volume &vol, const FileRegistry &files)
  {
    const int nfiles = files.count ();
    if (nfiles <= 0)
      {
	return {};
      }

    std::vector<int> idx (static_cast<size_t> (nfiles), -1);
    std::vector<std::unordered_map<int, long>> peer (static_cast<size_t> (nfiles));
    std::vector<FragmentationEntry> out;

    const auto &owners = vol.read ().owner;
    for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
      {
	const int o = owners[static_cast<size_t> (s)];
	const int prev = (s > 0) ? owners[static_cast<size_t> (s - 1)] : -1;
	if (o < 0 || o >= nfiles)
	  {
	    continue;
	  }
	if (idx[static_cast<size_t> (o)] < 0)
	  {
	    idx[static_cast<size_t> (o)] = static_cast<int> (out.size ());
	    FragmentationEntry entry;
	    entry.fileIdx = o;
	    entry.volid = vol.volId ();
	    out.push_back (entry);
	  }
	FragmentationEntry &fe = out[static_cast<size_t> (idx[static_cast<size_t> (o)])];
	fe.sectors++;
	if (prev != o)
	  {
	    fe.extents++;
	    if (prev >= 0 && prev < nfiles)
	      {
		peer[static_cast<size_t> (o)][prev]++;
		peer[static_cast<size_t> (prev)][o]++;
	      }
	  }
      }

    for (auto &fe : out)
      {
	int best = -1;
	long bestc = 0;
	for (const auto &kv : peer[static_cast<size_t> (fe.fileIdx)])
	  {
	    if (kv.second > bestc || (kv.second == bestc && (best < 0 || kv.first < best)))
	      {
		bestc = kv.second;
		best = kv.first;
	      }
	  }
	fe.peerIdx = (bestc > 0) ? best : -1;
	fe.peerBoundaries = bestc;
	fe.density = (fe.sectors > 0) ? (static_cast<double> (fe.extents) / static_cast<double> (fe.sectors)) : 0.0;
      }

    std::stable_sort (out.begin (), out.end (), [] (const FragmentationEntry &x, const FragmentationEntry &y) {
      const bool fx = (x.extents > 1);
      const bool fy = (y.extents > 1);
      if (fx != fy)
	{
	  return fx;
	}
      if (!fx)
	{
	  return false;
	}
      const double sx = static_cast<double> (x.extents) * (x.sectors > 1 ? std::log2 (static_cast<double> (x.sectors)) : 1.0);
      const double sy = static_cast<double> (y.extents) * (y.sectors > 1 ? std::log2 (static_cast<double> (y.sectors)) : 1.0);
      return sx > sy;
    });
    return out;
  }
} // namespace cub_volmap
